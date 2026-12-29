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
        const source={amount:7}, via={get(t,k,r){return Reflect.get(t,k,r);}};
        const passthrough=new Proxy(source,via);
        const direct=new Proxy(source,{get(t,k){return t[k];}});
        const dense=[1,3,5], indexed=new Proxy(dense,via);
        for (let i=0;i<64;++i)
            check(passthrough.amount===7 && direct.amount===7 && indexed[i%3]===dense[i%3], "forwarding");
        const saved=Reflect.get;
        let calls=0;
        try {
            Reflect.get=function(t,k,r){calls++;return typeof k==="string" ? 13 : 0};
            check(passthrough.amount===13 && indexed[0]===13 && calls===2, "replaced Reflect.get");
            Object.defineProperty(Reflect,"get",{configurable:true,get(){ calls++; return saved; }});
            check(passthrough.amount===7 && indexed[2]===5 && calls===4, "method getter");
        } finally {
            Object.defineProperty(Reflect,"get",{configurable:true,writable:true,value:saved});
        }
        const savedReflect=globalThis.Reflect;
        try {
            globalThis.Reflect={get(){ return 23; }};
            check(passthrough.amount===23, "replaced global");
        } finally { globalThis.Reflect=savedReflect; }
        Object.defineProperty(source,"amount",{get(){return this===source ? 3 : 9;}});
        check(passthrough.amount===9 && direct.amount===3, "changed descriptor");
        delete dense[1];
        Object.setPrototypeOf(dense,{get 1(){return this===indexed ? 8 : 4;}});
        check(indexed[1]===8, "forwarded index hole");
        via.get=async function(t,k,r){return Reflect.get(t,k,r);};
        check(indexed[0] instanceof Promise, "async trap");
        via.get=function*(t,k,r){return Reflect.get(t,k,r);};
        check(indexed[0].next().value===1, "generator trap");
        via.get=function(t,k,r){ return Reflect.get(t,k,r)+1; };
        check(indexed[2]===6, "non-identity trap");
        via.get=function(t,k,k){return t[k];};
        check(Reflect.get(new Proxy({a:77,amount:1},via),"amount","a")===77, "duplicate parameter");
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

void dataPaths(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function check(ok, message) { if (!ok) throw new Error(message); }
        const seq = () => Array.from({length:80}, (_,i)=>i);
        const xs = seq(), factor = 3;
        check(xs.map((x,i)=>x*factor+i)[79] === 316, "captured factor");
        check(xs.filter(x=>x%2).reduce((a,b)=>a+b,0) === 1600, "filter and reduce");
        check(xs.reduceRight((a,b)=>a-b) === 79-78*79/2, "implicit seed");
        check(xs.reduceRight((a,b,i)=>a+b+i, -1) === 6319, "reduce index");
        check(xs.map((x,i,arr)=>arr===xs && i===x).every(Boolean), "array argument");
        const special = seq();
        special[0] = -0; special[1] = NaN; special[2] = Infinity;
        const copy = special.map(x=>x*2);
        check(Object.is(copy[0],-0) && Number.isNaN(copy[1]) && copy[2]===Infinity, "IEEE arithmetic");
        check(special.includes(NaN) && special.indexOf(NaN)===-1 && special.indexOf(+0)===0, "NaN search");
        check(special.lastIndexOf(42,-2)===42 && special.indexOf(77,-1)===-1, "negative start");
        check(special.indexOf(42, {valueOf(){ special.length=5; return 0; }})===-1, "coerced start");
        let hits=0;
        const mixed=seq();
        mixed[55]={valueOf(){ hits++; mixed[56]=100; return 9; }};
        const m=mixed.map(x=>x+1);
        check(hits===1 && m[55]===10 && m[56]===101, "object conversion order");
        let seen=0;
        const mut=seq();
        const out=mut.map(x=>{ if(!x) delete mut[17]; seen++; return x; });
        check(!(17 in out) && out.length===80 && seen===79, "callback deletes next item");
        try { xs.filter(x=>{ if (x===23) throw 42; }); throw 0; }
        catch (e) { check(e===42, "abrupt completion"); }
        const sparse=seq();
        delete sparse[17];
        const proto=Object.create(Array.prototype);
        Object.defineProperty(proto,17,{get(){ hits++; return 900; }});
        Object.setPrototypeOf(sparse, proto);
        check(sparse.indexOf(900)===17 && sparse.lastIndexOf(900)===17 &&
              sparse.map(x=>x+1)[17]===901 && [].concat(sparse)[17]===900 && hits===5, "prototype index");
        const species=seq();
        let writes=0;
        species.constructor = {[Symbol.species]:function(){
            return new Proxy({}, {defineProperty(t,k,d){ writes++; return Reflect.defineProperty(t,k,d); }});
        }};
        check(species.map(x=>x*2)[79]===158 && writes===80, "custom map species");
        check(species.concat([8])[80]===8 && writes===162, "custom concat species");
        const spread=[3,4];
        Object.defineProperty(spread,Symbol.isConcatSpreadable,{get(){ spread[1]=7; return true; }});
        const joined=[1,,2].concat(spread,[8,9]);
        check(!(1 in joined) && joined.join() === "1,,2,3,7,8,9", "spread and holes");
        const cyclic=[1,2];
        cyclic.push(cyclic, null, undefined);
        check(cyclic.join(":")==="1:2:::", "recursive join");
        const change=[{toString(){ change[1]="new"; return "é"; }},"old"];
        check(change.join("🙂")==="é🙂new" && [-0,NaN,Infinity].join("|")==="0|NaN|Infinity", "join");
        check(Array(80).fill("é").join("分隔")==="é分隔".repeat(79)+"é", "wide join");
        const record={a:1,"é":2,"Ã©":3,"a\0b":4,"":5,"开发":6};
        for (const k of ["a","é","Ã©","a\0b","","开发","q".repeat(128),"q".repeat(129)]) {
            const value=Reflect.get(record,k) || 7;
            record[k]=value*2;
            check(record[k]===value*2 && Reflect.get(record,k)===value*2, "computed name");
        }
        Object.defineProperty(record,"locked",{value:17});
        const key="locked";
        record[key]=35;
        check(record[key]===17, "read-only field");

        const input='[{"id":1,"a":1,"a":2,"kind":"café"},'+
                    '{"id":2,"a":{"x":1,"y":"café"},"kind":"café"},'+
                    '{"id":3,"\\u0061":7,"kind":"开发","0":"zero","__proto__":true}]';
        const rows=JSON.parse(input);
        check(rows[0].a===2 && rows[1].a.y==="café" && rows[2].a===7 &&
              rows[2][0]==="zero" && rows[2].__proto__===true, "JSON transitions");
        const unusual={'a\n"\\':"\u0000\ud800", '中':"É🙂", "\0":"\\"};
        const text=JSON.stringify(unusual), parsed=JSON.parse(text);
        check(parsed['a\n"\\']==="\0\ud800" && parsed.中==="É🙂" && parsed["\0"]==="\\", "JSON escapes");
        let calls=0;
        check(JSON.stringify([{get a(){calls++;return 1;}},{toJSON(){calls++;return 2;}}])
              ==='[{"a":1},2]' && calls===2, "JSON observable fallback");
        let raw="";
        JSON.parse('[{"a":1e2},{"a":-0}]',(k,v,ctx)=>{ if (k==="a") raw+=ctx.source; return v; });
        check(raw==="1e2-0", "reviver source");
        for (const bad of ['[{"a":1},{"a"1}]','[{"a":1},{"a":1,}]','{"a":"\\q"}','"a\nb"']) {
            try { JSON.parse(bad); throw 0; } catch (e) { check(e instanceof SyntaxError,"bad JSON"); }
        }
    )JS");
    auto extended = ctx.parseJson("[{a:1,'abc':2},{a:2,'abc':4},{ab:3,'abc':5}]", "<test>",
                                  rockjs::JsonSyntax::Extended);
    check(ctx.getProperty(ctx.getPropertyAtIndex(extended, 2), u"ab").asNumber() == 3,
          "extended JSON names");
}

void conversions(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.setProperty(ctx.globalObject(), u"compat", ctx.makeBoolean(options.quickJSCompatibility));
    ctx.run(R"JS(
        const buffer=new ArrayBuffer(16,{maxByteLength:32});
        const fixed=new DataView(buffer,4,8), tracking=new DataView(buffer,4);
        function invalid(view) {
            for (const name of ["byteLength","byteOffset"]) {
                try {
                    const value=view[name];
                    if (compat || value!==0) throw new Error("out-of-bounds view");
                } catch (e) { if (!compat || !(e instanceof TypeError)) throw e; }
            }
            try { view.getUint8(0); throw new Error("out-of-bounds read"); }
            catch (e) { if (!(e instanceof TypeError || (compat && e instanceof RangeError))) throw e; }
        }
        buffer.resize(3);
        invalid(fixed);
        invalid(tracking);
        buffer.resize(20);
        if (fixed.byteLength!==8 || tracking.byteLength!==16 || tracking.byteOffset!==4)
            throw new Error("restored DataView");
        buffer.transfer();
        invalid(fixed);
        invalid(tracking);
        let reads=0, writes=0;
        const single={length:1,get 0(){ reads++;return 1; },set 0(v){ writes++; }};
        if (Array.prototype.sort.call(single)!==single || reads!==+compat || writes!==0)
            throw new Error("single item sort");
        if (Array.prototype.toSorted.call(single)[0]!==1 || reads!==1+compat)
            throw new Error("single item copy");
        const values = [-2147483648,-32768,-128,-1,0,1,127,255,32767,65535,16777217,2147483647,4294967295];
        for (const Src of [Int8Array,Uint8Array,Uint8ClampedArray,Int16Array,Uint16Array,Int32Array,Uint32Array]) {
            for (const Dst of [Float32Array,Float64Array]) {
                const src=new Src(values), result=new Dst(src.length+1);
                result.set(src,1);
                for (let i=0; i<src.length; ++i) {
                    const n=Dst===Float32Array ? Math.fround(src[i]) : src[i];
                    if (result[1+i]!==n) throw new Error("numeric conversion");
                }
                for (const [from,to] of [[0,0],[0,8],[8,0],[8,8],[0,128]]) {
                    const storage=new ArrayBuffer(256);
                    const input=new Src(storage,from,src.length);
                    input.set(src);
                    const copy=storage.slice(0);
                    const source=compat ? new Src(copy,from,src.length) : Array.from(input);
                    const expected=new Dst(copy,to,src.length), actual=new Dst(storage,to,src.length);
                    for (let i=0; i<src.length; ++i) expected[i]=source[i];
                    actual.set(input);
                    if (new Uint8Array(storage).join()!==new Uint8Array(copy).join())
                        throw new Error("overlapping typed copy");
                }
            }
        }
        const storage=new ArrayBuffer(4096*8);
        const input=new Uint16Array(storage,0,4096), output=new Float32Array(storage,4,4096);
        input.fill(257);
        output.set(input);
        if (output[0]!==257 || (!compat && output[4095]!==257)) throw new Error("deferred fill");
    )JS");
}

void hostLifetime(rockjs::RunOptions options) {
    options.memoryLimit = 1 << 20;
    auto closed = [&] {
        Context ctx(std::cout, options);
        auto kept = ctx.makeObject();
        auto original = ctx.makeNumber(-0.);
        auto alias = original;
        auto nan = ctx.makeNumber(std::nan(""));
        auto before = ctx.memoryUsage();
        for (int i = 0; i < 20000; ++i) {
            auto row = ctx.makeObject();
            ctx.setProperty(row, u"item", ctx.makeUtf8String("Transient item from native code"));
            ctx.setProperty(row, u"id", ctx.makeNumber(i));
            if (i == 42)
                ctx.setProperty(kept, u"row", row);
            check(ctx.getProperty(row, u"id").asNumber() == i, "host value");
        }
        check(ctx.memoryUsage().gcCount > before.gcCount, "host-only collection");
        check(ctx.getProperty(ctx.getProperty(kept, u"row"), u"id").asNumber() == 42, "live object");
        check(std::signbit(alias.asNumber()) && std::isnan(nan.asNumber()), "live numbers");
        auto retain = ctx.makeFunction(u"retain", 1, [&](const Handle &, std::span<const Handle> args) {
            ctx.collectGarbage();
            const auto count = ctx.memoryUsage().gcCount;
            auto copy = ctx.makeObject();
            ctx.setProperty(copy, u"ref", args[0]);
            check(ctx.memoryUsage().gcCount == count, "reentrant collection");
            return copy;
        });
        ctx.setProperty(ctx.globalObject(), u"retain", retain);
        ctx.setGCThreshold(128);
        auto result = ctx.evaluateScript("retain({answer:42})");
        ctx.collectGarbage();
        check(ctx.getProperty(ctx.getProperty(result, u"ref"), u"answer").asNumber() == 42,
              "callback result");
        ctx.setGCThreshold(0);
        for (int i = 0; i < 3; i++) {
            ctx.run("for (let k=0;k<1024;++k) String(k)");
            ctx.collectGarbage();
            check(ctx.evaluateScript("String(513)").asString() == u"513", "conversion after GC");
        }
        return alias;
    }();
    expect<rockjs::Error>([&] { closed.kind(); }, "closed context handle");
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
            dataPaths(options);
            options.stackSize = 1 << 20;
            dataPaths(options);
            conversions(options);
            hostLifetime(options);
            options.stackSize = 0;
            options.quickJSCompatibility = true;
            conversions(options);
            proxies(options);
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
