#include <cmath>
#include <iostream>
#include <rockjs/engine.hpp>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using rockjs::Context;
using Handle = Context::ValueHandle;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

template <class Exception, class F> void expect(F action, const char *message) {
    try {
        action();
    } catch (const Exception &) {
        return;
    }
    throw std::runtime_error(message);
}

void proxies(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function check(b,m) { if (!b) throw new Error(m); }
        function rejects(f) {
            try { f(); } catch (e) { if(e instanceof TypeError) return; throw e; }
            throw new Error("expected TypeError");
        }
        const key = Symbol("x"), target = {x:1, "长键🙂":3, [key]:4};
        let count = 0;
        const handler = {get(t,k,r) { count++; return Reflect.get(t,k,r); }};
        const proxy = new Proxy(target,handler);
        check(proxy.x===1 && proxy["长键🙂"]===3 && proxy[key]===4 && count===3, "keys");
        handler.get = (t,k) => t[k]+1;
        check(proxy.x===2, "handler mutation");
        delete handler.get;
        Object.setPrototypeOf(handler,{get(t,k){ return t[k]+2; }});
        check(proxy.x===3, "inherited trap");
        const proto = {get x(){return this.y}};
        const receiver = new Proxy(Object.create(proto),{get:Reflect.get});
        check(Reflect.get(receiver,"x",{y:42})===42, "receiver");
        const inherited = Object.create(new Proxy({x:2},{get(t,k,r){ return t[k] + r.z; }}));
        inherited.z=5;
        check(inherited.x===7, "inherited proxy");
        const inner = new Proxy({x:12},{get(t,k) { if (k==="oops") throw 1; return t[k]; }});
        const outer = new Proxy({x:5},{get(t,k,r){
            try { inner.oops; } catch(e) { check(e===1,"nested throw"); }
            let n = inner.x+t[k];
            delete t.x; t.y=1; t.x=6;
            return n+Reflect.get(t,k,r)+Reflect.get({x:1},k)+t["y"];
        }});
        check(outer.x===25, "nested key and shape change");
        const values = [3,4,5];
        const list = new Proxy(values,{get(t,k,r) {
            check(typeof k==="string","index key");
            if(k==="1") { delete t[1]; Object.setPrototypeOf(t,{1:9}); }
            if(k==="2") Object.defineProperty(t,k,{get(){return this[0]+1}});
            return Reflect.get(t,k,r);
        }});
        check(list[-0]===3 && list[1]===9 && list[2]===4, "dense holes and accessors");
        const echo = new Proxy([], {get(t,k){return k}});
        check(echo[4294967294]==="4294967294" && echo[1.5]==="1.5" && echo[-2]==="-2", "indices");
        const revoked=Proxy.revocable({}, {});
        revoked.revoke(); rejects(()=>revoked.proxy.x);
        const rev=Proxy.revocable({a:1}, {get get() { rev.revoke(); return (t,k)=>t[k]; }});
        check(rev.proxy.a===1,"revoked in trap lookup");
        rejects(()=>rev.proxy.a);
        rejects(()=>new Proxy(new String("x"),{get(){return 9}}).length);
        const fixed = Object.freeze({x:-0,n:NaN});
        const bad = new Proxy(fixed,{get(t,k) {return k==="x"?0:NaN},set(){return true}});
        rejects(()=>bad.x); rejects(()=>Reflect.set(bad,"x",0));
        check(Number.isNaN(bad.n) && Reflect.set(bad,"x",-0), "SameValue");
        rejects(()=>new Proxy({x:1},{get(t,k){Object.freeze(t);return 2}}).x);
        rejects(()=>Reflect.set(new Proxy({x:1},{set(t){Object.freeze(t);return true}}),"x",2));
        const missing=Object.defineProperty({},"a",{get:undefined,set:undefined});
        const fake=new Proxy(missing,{get(){return 5},set(){return true}});
        rejects(()=>fake.a); rejects(()=>Reflect.set(fake,"a",1));
        rejects(()=>new Proxy(Object.freeze([4]),{get(){return 9}})[0]);
        rejects(()=>new Proxy(Object.freeze([4]),{get(){return 9}}).length);
        const nested=new Proxy(new Proxy(fixed,{}),{get(){return 8}});
        rejects(()=>nested.x);
        const p=new Proxy({v:3},{get(t,k,r){return Reflect.get(t,k,r)}});
        function repeatedly() {let sum=0;for(let i=0;i<20000;i++)sum+=p.v;return sum}
        check(repeatedly()===60000,"warm proxy");
    )JS");
    ctx.collectGarbage();
    check(ctx.evaluateScript("repeatedly()").asNumber() == 60000, "proxy after GC");
}

std::vector<std::string> keys(Context &ctx, const Handle &object, bool enumerable) {
    std::vector<std::string> result;
    for (const auto &key : ctx.ownPropertyKeys(object, Context::PropertyKeyKind::String, enumerable))
        result.push_back(ctx.toUtf8(key));
    return result;
}

void records(rockjs::RunOptions options) {
    std::atomic<bool> stop = false;
    options.interruptFlag = &stop;
    Context ctx(std::cout, options);
    auto rows = ctx.evaluateScript(R"JS([
        {id:1, "名称🙂":"a\0é🙂", ok:true, n:null, u:undefined},
        {id:-0, "名称🙂":"二", ok:false, n:null, u:undefined},
        {z:NaN, w:Infinity}, {}, Object.defineProperty({a:4},"hidden",{value:8})
    ])JS");
    auto first = ctx.getPropertyAtIndex(rows, 0);
    check(keys(ctx, first, true) == std::vector<std::string>{"id", "名称🙂", "ok", "n", "u"},
          "record keys");
    check(ctx.ownPropertyKeys(first, Context::PropertyKeyKind::Symbol).empty(), "string keys only");
    const auto boxed = ctx.evaluateScript("new String('abc')");
    check(keys(ctx, boxed, true) == std::vector<std::string>{"0", "1", "2"}, "boxed string");
    const auto mixed = ctx.evaluateScript("({w:1, 8:2, 0:3, [Symbol('a')]:4, z:5})");
    check(keys(ctx, mixed, true) == std::vector<std::string>{"0", "8", "w", "z"} &&
              ctx.ownPropertyKeys(mixed, Context::PropertyKeyKind::Symbol).size() == 1,
          "mixed keys");
    const auto hidden = ctx.evaluateScript("Object.defineProperty({a:1},'b',{value:2})");
    check(keys(ctx, hidden, true) == std::vector<std::string>{"a"} &&
              keys(ctx, hidden, false) == std::vector<std::string>{"a", "b"},
          "attribute filters");
    size_t seen = 0;
    auto inspect = [&](std::span<Context::RecordField> fields) {
        switch (seen++) {
        case 0:
        case 1: {
            check(fields.size() == 5 && fields[0].name == "id" && fields[1].name == "名称🙂",
                  "field order");
            auto text = std::move(std::get<std::string>(fields[1].value));
            check(text == (seen == 1 ? std::string("a\0é🙂", 8) : "二"), "UTF-8");
            const auto id = std::get<double>(fields[0].value);
            check(seen == 1 ? id == 1 : (id == 0 && std::signbit(id)), "number conversion");
            check(std::get<bool>(fields[2].value) == (seen == 1) &&
                      std::holds_alternative<std::nullptr_t>(fields[3].value) &&
                      std::holds_alternative<std::monostate>(fields[4].value),
                  "scalar fields");
            ctx.collectGarbage();
            break;
        }
        case 2:
            check(fields.size() == 2 && std::isnan(std::get<double>(fields[0].value)) &&
                      std::isinf(std::get<double>(fields[1].value)),
                  "nonfinite");
            break;
        case 3:
            check(fields.empty(), "empty record");
            break;
        case 4:
            check(fields.size() == 1 && fields[0].name == "a", "non-enumerable field");
            break;
        }
    };
    check(ctx.visitDataRecords(rows, inspect) && seen == 5, "ordinary records");
    check(ctx.visitDataRecords(ctx.evaluateScript("[]"), inspect) && seen == 5, "empty array");
    ctx.run("let effects=0; const traps={get(){effects++},ownKeys(){effects++;return []}}");
    for (const auto *source :
         {"null", "{}", "[1]", "[{},,{}]", "[{},null]", "[new String('abc')]", "[{}, {x:1n}]",
          "[{x:undefined},{get a(){effects++;return 1}}]", "[{x:{}}]", "[{0:1}]",
          "[Object.freeze({a:4})]", "[{},new Proxy({},traps)]", "new Proxy([],traps)",
          "Object.defineProperty([{}],0,{get(){effects++;return {}}})"}) {
        auto input = ctx.evaluateScript(source);
        check(!ctx.visitDataRecords(input, inspect), source);
    }
    check(seen == 5 && ctx.evaluateScript("effects").asNumber() == 0, "preflight side effects");
    Context other(std::cout);
    expect<rockjs::Error>([&] { other.visitDataRecords(rows, inspect); }, "foreign handle");
    auto callback = ctx.makeFunction(u"read", 1, [&](const Handle &, std::span<const Handle> args) {
        expect<int>(
            [&] {
                ctx.visitDataRecords(args[0], [&](auto) {
                    expect<rockjs::Error>([&] { ctx.setPropertyAtIndex(args[0], 0, first); },
                                          "mutation");
                    throw 42;
                });
            },
            "visitor exception");
        ctx.setProperty(first, u"id", ctx.makeNumber(123));
        return ctx.getProperty(first, u"id");
    });
    check(ctx.call(callback, {&rows, 1}).asNumber() == 123, "callback re-entry restored");
    expect<rockjs::HostInterrupt>([&] { ctx.visitDataRecords(rows, [&](auto) { stop = true; }); },
                                  "cancel during visit");
    stop = false;
    ctx.collectGarbage();
    check(ctx.getProperty(first, u"id").asNumber() == 123, "cancel recovery");
}

void garbage(rockjs::RunOptions options) {
    options.memoryLimit = 4 << 20;
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        const root = {}, map = new WeakMap(), ref = new WeakRef(root);
        map.set(root,{v:123});
        let retained;
        function rebuild() {
            const a = [];
            for(let i=0;i<1500;i++) a.push({x:i+"px", tag:"entry "+i, key:"k"+i});
            retained=a;
            return a.length;
        }
    )JS");
    size_t warm = 0;
    for (int pass = 0; pass < 32; ++pass) {
        check(ctx.evaluateScript("rebuild()").asNumber() == 1500, "rebuild");
        if (pass % 8 == 7) {
            ctx.collectGarbage();
            const auto usage = ctx.memoryUsage();
            check(usage.peakAllocatedBytes <= options.memoryLimit, "account limit");
            if (!warm)
                warm = usage.allocatedBytes;
            check(usage.allocatedBytes <= warm + (256 << 10), "growing live graph");
        }
    }
    check(ctx.evaluateScript("map.get(ref.deref()).v").asNumber() == 123, "weak graph");
    auto longKey = ctx.evaluateScript("({['a'.repeat(120)]:1})");
    auto initial = ctx.memoryUsage().gcCount;
    for (int i = 0; i < 8000; ++i)
        check(ctx.ownPropertyKeys(longKey).size() == 1, "host enumeration");
    check(ctx.memoryUsage().gcCount > initial, "no collection during host enumeration");
    auto adaptive = ctx.memoryUsage();
    check(adaptive.gcThreshold == 0 && adaptive.gcCount > 4, "adaptive collection");
    ctx.setGCThreshold(4096);
    ctx.evaluateScript("rebuild()");
    auto fixed = ctx.memoryUsage();
    check(fixed.gcThreshold == 4096 && fixed.gcCount > adaptive.gcCount, "fixed threshold");
    ctx.setGCThreshold(0);
    ctx.collectGarbage();
    auto end = ctx.memoryUsage();
    check(end.gcThreshold == 0 && end.gcCount > fixed.gcCount, "manual collection");
    expect<rockjs::MemoryLimitExceeded>([&] { ctx.setMemoryLimit(end.allocatedBytes - 1); },
                                        "lower limit");
    expect<rockjs::MemoryLimitExceeded>([&] { ctx.evaluateScript("new ArrayBuffer(8388608)"); },
                                        "memory limit");
    ctx.collectGarbage();
    check(ctx.evaluateScript("retained[1499].tag").kind() == Handle::Kind::String, "OOM recovery");
}
} // namespace

int main() {
    try {
        for (auto backend : {rockjs::Backend::Register, rockjs::Backend::Stack}) {
            rockjs::RunOptions options;
            options.backend = backend;
            proxies(options);
            records(options);
            garbage(options);
            options.quickJSCompatibility = true;
            proxies(options);
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
