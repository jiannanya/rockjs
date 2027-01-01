#include <cmath>
#include <iostream>
#include <memory>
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

void dispatchStackBudget(rockjs::RunOptions options) {
    options.stackSize = 512 * 1024;
    Context ctx(std::cout, options);
    // Keep ordinary script frames live across a native reducer and proxy
    // trap. The finally blocks also check that each frame unwinds once.
    ctx.run(R"JS(
        let exits = 0;
        const row = new Proxy({value: 34}, {get(obj, key) { return obj[key] }});
        function read(n) {
            try {
                return n ? 1 + read(n - 1) : [row].reduce((sum, item) => sum + item.value, 0);
            } finally { ++exits }
        }
        function overflow() { return 1 + overflow() }
    )JS");
    check(ctx.evaluateScript("read(8)").asNumber() == 42, "nested dispatch within stack budget");
    check(ctx.evaluateScript("exits").asNumber() == 9, "nested dispatch unwinding");
    ctx.setStackSize(128 * 1024);
    try {
        ctx.evaluateScript("overflow()");
        throw std::runtime_error("missing stack overflow");
    } catch (const rockjs::Error &error) {
        check(std::string_view(error.what()).find("stack overflow") != std::string_view::npos,
              "wrong error at stack limit");
    }
    ctx.setStackSize(options.stackSize);
    check(ctx.evaluateScript("read(8)").asNumber() == 42, "stack overflow recovery");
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
        const writeTarget={v:1}, writer={set(t,k,v,r){t[k]=v;return true}};
        const write=new Proxy(writeTarget,writer);
        const listTarget=[1,2,3,4], writeList=new Proxy(listTarget,writer);
        for(let i=0;i<256;i++) { write.v=i; writeList[i%4]=i; }
        check(writeTarget.v===255 && listTarget.join()==="252,253,254,255","forwarded set");
        check(Reflect.set(write,"v",42,{}) && writeTarget.v===42, "ignored receiver");
        let setter=0;
        Object.defineProperty(writeTarget,"v",{set(x){setter+=x}});
        write.v=7;
        delete listTarget[2];
        Object.setPrototypeOf(listTarget,{set 2(x){setter+=x}});
        writeList[2]=11;
        check(setter===18 && !Object.hasOwn(listTarget,2),"setter and inherited hole");
        const readOnly=Object.defineProperty({},"v",{value:1});
        rejects(()=>Reflect.set(new Proxy(readOnly,writer),"v",9));
        check(readOnly.v===1,"fixed property unchanged");
        const more=new Proxy({v:9},writer);
        writer.set=function(t,k,v,v){t[k]=v;return true};
        check(Reflect.set(more,"v",3,80) && more.v===80, "duplicate write parameter");
        writer.set=function(t,k,v){ t[k]=v+1; return false };
        check(!Reflect.set(more,"v",41) && more.v===42, "changed trap");
        writer.set=function*(t,k,v){t[k]=v;return true};
        more.v=1;
        check(more.v===42,"generator set");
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

void forwardingLoops(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function verify(x,msg){if(!x)throw new Error(msg)}
        function read(p){let s=0;for(let i=0;i<128;i++)s+=p.x;return s}
        function byKey(p,k){let s=0;for(let i=0;i<128;i++)s+=p[k];return s}
        function write(p){for(let i=0;i<128;i++)p.x=i}
        function stream(p){let s=0;for(let i=0;i<128;i++)s+=p[i];return s}
        function store(p){for(let i=7;i<128;i++)p[i]=i+1}
        const data={x:2,"名字":3}, handler={
            get(t,k,r){return Reflect.get(t,k,r)},
            set(t,k,v){t[k]=v;return true}
        };
        const p=new Proxy(data,handler);
        verify(read(p)===256 && byKey(p,"名字")===384,"forward");
        data.x=4;
        verify(byKey(p,"x")===512,"different key");
        const saved=Reflect.get;
        let hits=0;
        Reflect.get=function(){hits++;return 9};
        verify(read(p)===1152 && hits===128,"replaced Reflect.get");
        Reflect.get=saved;
        let conversions=0;
        verify(byKey(p,{toString(){conversions++;return "x"}})===512 && conversions===128,"key effects");
        function changingKey(p,k) {
            let s=0;
            for(let i=0;i<128;i++){s+=p[k]; k="名字"}
            return s;
        }
        verify(changingKey(p,"x")===385,"updated key");
        write(p);
        verify(data.x===127,"forward set");
        handler.get=function(t,k){hits++; return t[k]+1};
        function mixed(p){let s=0;for(let i=0;i<128;i++){p.x=i;s+=p.x}return s}
        verify(mixed(p)===8256 && hits===256,"read after write");
        handler.get=Reflect.get;
        const pair=Proxy.revocable(data,handler);
        verify(read(pair.proxy)===16256,"native forwarding");
        pair.revoke();
        let rejected=false;
        try{read(pair.proxy)}catch(e){rejected=e instanceof TypeError}
        verify(rejected,"revocation");
        hits=0;
        const observable=new Proxy(data,{get get(){hits++;return Reflect.get}});
        verify(read(observable)===16256 && hits===128,"handler getter");
        hits=0;
        const access=new Proxy({get x(){hits++;return this===access?5:9}},handler);
        verify(read(access)===640 && hits===128,"inherited receiver");
        const a=Array.from({length:160},(_,i)=>i), proxy=new Proxy(a,handler);
        verify(stream(proxy)===8128,"packed input");
        store(a);
        verify(a.length===160 && a[6]===6 && a[127]===128 && a[128]===128 && a[159]===159,"store range");
        a.fill(1);
        store(proxy);
        verify(a.length===160 && a[6]===1 && a[127]===128 && a[128]===1 && a[159]===1,"proxy store range");
        const typed=new Int32Array(160), plain={};
        store(typed);
        store(plain);
        verify(typed[7]===8 && typed[127]===128 && typed[128]===0 && plain[127]===128,"store fallback");
        function pattern(p){for(let i=-0;i<128;i++)p[i]=i%7*2}
        pattern(proxy);
        verify(Object.is(a[0],-0) && a[127]===2 && a[128]===1 && a.length===160,"periodic projection");
        const short=[0,1,2,3,4,5,6];
        store(short);
        verify(short.length===128 && short[127]===128,"store extension");
        const proto=Object.create(Array.prototype);
        hits=0;
        Object.defineProperty(proto,63,{get(){hits++;return 100},set(v){hits+=v}});
        Object.setPrototypeOf(a,proto);
        delete a[63];
        store(proxy);
        verify(hits===64 && !Object.hasOwn(a,63),"inherited setter");
        stream(proxy);
        verify(hits===65,"inherited getter");
        let calls=0;
        const deny=new Proxy(a,{set(t,k,v,r){calls++;verify(k==="0"&&r===deny,"key or receiver");return false}});
        rejected=false;
        try{(function(k){"use strict";deny[k]=2})(-0)}catch(e){rejected=e instanceof TypeError}
        verify(rejected && calls===1,"strict numeric assignment");
        const symbol=Symbol(), target={};
        const nested=new Proxy(new Proxy(target,handler),handler);
        for (const key of ["é","名字",symbol,7]) {
            nested[key]=17;
            verify(target[key]===17 && nested[key]===17,"nested proxy write");
        }
    )JS");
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
    auto repeated = ctx.evaluateScript("Array.from({length:64},(_,i)=>({name:i<32?'同一🙂':'Other'}))");
    size_t labels = 0;
    check(ctx.visitDataRecords(repeated,
                               [&](auto fields) {
                                   auto text = std::move(std::get<std::string>(fields[0].value));
                                   check(text == (labels++ < 32 ? "同一🙂" : "Other"), "moved label");
                                   fields[0].value = false;
                               }) &&
              labels == 64,
          "repeated strings");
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

void packedArrays(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function check(ok,what){ if(!ok) throw new Error(what); }
        function rejects(fn){
            try { fn() } catch(e) { if(e instanceof TypeError) return; throw e; }
            throw new Error("expected TypeError");
        }
        function literal(){return [0,1,2,3,4,5,6,7]}
        for(let i=0;i<8;i++) {
            const a=literal();
            check(a.shift()===0 && a.unshift(-1,0)===9,"head");
            check(a.splice(1,3,8,9).join()==="0,1,2","splice return");
            a.splice(-1,0,10,11);
            a.copyWithin(1,0,4).copyWithin(7,8);
            check(a.reverse().join()==="7,7,11,6,5,3,9,8,-1,-1","overlap");
            check(a.toReversed().with(-1,0).toSpliced(1,8).join()==="-1,0","copy");
            check(literal().join()==="0,1,2,3,4,5,6,7","shared literal");
        }
        const b=literal();
        b.copyWithin({valueOf(){delete b[1]; return 4}},0,2);
        check(!(5 in b) && b[4]===0 && Object.hasOwn(b.toReversed(),2),"hole after coercion");
        const c=literal();
        Object.defineProperty(c, "constructor",{get(){c[2]=19;delete c[3];return Array}});
        const removed=c.splice(2,2,90);
        check(removed[0]===19 && !(1 in removed) && c[2]===90 && c[3]===4,"species changes");
        let seen;
        const d=literal();
        Object.setPrototypeOf(d,{set 8(x){seen=x}});
        Array.prototype.unshift.call(d,10);
        check(seen===7 && d.length===9 && !Object.hasOwn(d,8),"inherited setter");
        rejects(()=>Object.freeze(literal()).reverse());
        rejects(()=>Object.seal(literal()).shift());
        rejects(()=>Object.defineProperty(literal(),"length",{writable:false}).splice(1,2));
        const rows=Array.from({length:256},(_,id)=>({id,enabled:id%2===0,tag:"r"+id}));
        for(let j=0;j<4;j++){
            check(rows.map(r=>r.tag)[255]==="r255" && rows.filter(r=>r.enabled)[42]===rows[84],"project");
            check(rows.map((r,i)=>r.id+i)[3]===6 && rows.map(r=>r.id*r.id)[7]===49,"expression");
            check(rows.reduce((a,r)=>a+r.id,0)===32640,"sum");
            check(rows.reduceRight((a,r)=>a-r.id,0)===-32640,"right sum");
            check(rows.find(r=>r.id>=60)===rows[60] && rows.findLastIndex(r=>r.id<50)===49,"find");
            check(rows.findLast(r=>r.enabled)===rows[254] && rows.findIndex(r=>r.id<0)===-1,"index");
            check(rows.every(r=>r.id<256) && !rows.some(r=>r.id>255),"predicate");
            check(rows.map(r=>r===r.id).every(x=>!x) && rows.map(r=>r.id+r.tag)[3]==="3r3","mixed");
            const ids=rows.map(r=>r.id);
            check(ids.reduceRight((a,v)=>a-v)===-32130 && ids.findLast(v=>v%2)===255,"no seed");
            check(ids.toSorted((a,b)=>b-a)[0]===255 && ids[0]===0,"toSorted");
        }
        const zeros=Array.from({length:256},(_,i)=>[1,-0,+0,-1][i%4]);
        const sorted=zeros.toSorted((a,b)=>a-b);
        check(Object.is(sorted[64],-0) && Object.is(sorted[65],0) && zeros[0]===1,"stable zeros");
        let calls=0;
        Object.defineProperty(rows[128],"id",{get(){calls++; rows[129].id=500;return 128}});
        check(rows.some(r=>r.id===3) && calls===0,"short circuit");
        check(rows.map(r=>r.id)[129]===500 && calls===1,"accessor mutation");
        rows[15].id={valueOf(){calls++;return 15}};
        check(rows.findIndex(r=>r.id>15)===16 && calls===2,"coerce once");
        delete rows[10];
        check(!(10 in rows.map(r=>r.id)) && rows.findIndex(r=>r===undefined)===10,"sparse array");
        const input='[{"a":1,"b":2,"c":3,"d":4,"e":5,"f":6,"g":7,"h":8,"i":9},'+
            '{"a":2,"b":3,"c":4,"d":5,"e":6,"b":8,"f":9},'+
            '{"a":3,"b":4,"c":{"z":42},"d":6,"0":8,"__proto__":7}]';
        const decoded=JSON.parse(input);
        check(decoded[0].i===9 && decoded[1].b===8 && decoded[1].f===9,"transition miss");
        check(decoded[2].c.z===42 && decoded[2].__proto__===7 && decoded[2][0]===8,"nested shape");
    )JS");
}

void propertyAndStringPaths(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function verify(ok, message) { if(!ok) throw new Error(message); }
        const fields={a:1,b:2,"é🙂":3}, names=["a","b","é🙂"];
        const proxy=new Proxy(fields,{get(t,k,r){return Reflect.get(t,k,r)}});
        function lookup() {
            for(let i=0;i<300;i++) {
                const key=names[i%3], n=i+7;
                fields[key]=n;
                verify(proxy[key]===n && fields[key]===n,"computed field");
            }
        }
        lookup();
        delete fields.a;
        fields.a=9;
        lookup();
        function invoke(base,key){return base[key](4)}
        const receiver={n:7, run(x){return this.n+x}};
        const sequence=[function(x){return this.length+x}];
        verify(invoke(receiver,"run")===11 && invoke(sequence,-0)===5,"indexed method receiver");
        Object.defineProperty(receiver,"run",{get(){return function(x){return this.n-x}}});
        verify(invoke(receiver,"run")===3,"indexed method redefinition");
        const index=new Proxy({"0":4},{});
        verify(index[-0]===4 && index["0"]===4,"canonical index");
        let calls=0;
        const changing=new Proxy(fields,{get get(){
            calls++;
            Object.defineProperty(fields,"b",{get(){return this.a+1},configurable:true});
            return Reflect.get;
        }});
        verify(changing[names[1]]===fields.a+1 && calls===2,"handler changed layout");
        Object.defineProperty(fields,"a",{value:17,writable:false});
        verify(proxy[names[0]]===17 && proxy[names[1]]===18,"getter receiver");
        verify(!Reflect.set(fields,names[0],2),"read-only slot");
        for(const n of [-0,0,7,1023,1024,-12345,0.125,1e-7,1e21,Infinity,-Infinity,NaN]) {
            const digits=String(n);
            for(const text of ["","é","中文🙂","A".repeat(48),"x".repeat(49)])
                verify(n+text===digits+text && text+n===text+digits,"number join");
        }

        const text="é\t\u0000\n\\\"中文\uD800🙂\uDC00";
        const rows=Array.from({length:16},(_,i)=>({
            opt:i%2?undefined:i, skipped:Symbol(), text, nested:{i}, tail:undefined}));
        const expected=JSON.stringify(rows, (k,v)=>v);
        verify(JSON.stringify(rows)===expected && JSON.parse(expected)[3].text===text,"quoted rows");
        const blank=Array.from({length:8},()=>({x:undefined,y:Symbol()}));
        verify(JSON.stringify(blank)==='[{},{},{},{},{},{},{},{}]',"empty rows");
        rows[10]={"a\n\"":"é","名":"中","5":null};
        Object.defineProperty(rows[13],"text",{get(){calls++;return 1}});
        rows[15].toJSON=()=>{calls++;return 2};
        calls=0;
        const copy=JSON.parse(JSON.stringify(rows));
        verify(calls===2 && copy[10]['a\n"']==="é" && copy[13].text===1 && copy[15]===2,"fallback");
        const numbers=Array.from({length:5000},(_,i)=>i%103===0?NaN:i%53===0?-0:i%47===0?i/7:
            i%5===0?-2147483648:i%7===0?2147483647:i);
        verify(JSON.stringify(numbers)===JSON.stringify(numbers,(k,v)=>v),"numeric chunks");
        function freshKeys(i) {
            const k=String.fromCharCode(97+i%3)+"x";
            const rec={ax:3,bx:4,cx:5};
            const target=new Proxy(rec,{get(t,k){return t[k]}});
            return rec[k]+target[k];
        }
    )JS");
    auto record = ctx.evaluateScript("globalThis.record={a:1,b:2}; record");
    for (int i = 0; i < 4; ++i)
        check(keys(ctx, record, i % 2) == std::vector<std::string>{"a", "b"}, "cached names");
    auto retained = ctx.ownPropertyKeys(record);
    ctx.run("Object.defineProperty(record,'b',{enumerable:false}); record.c=3");
    check(keys(ctx, record, true) == std::vector<std::string>{"a", "c"} &&
              keys(ctx, record, false) == std::vector<std::string>{"a", "b", "c"},
          "hidden after cached names");
    ctx.run("delete record.a;record.a=5");
    check(keys(ctx, record, true) == std::vector<std::string>{"c", "a"}, "new property order");
    for (int i = 0; i < 12; ++i) {
        ctx.collectGarbage();
        check(ctx.evaluateScript("freshKeys(" + std::to_string(i) + ")").asNumber() == 6 + 2 * (i % 3),
              "keys after GC");
    }
    check(retained[0].asString() == u"a" && retained[1].asString() == u"b", "retained names");
}

void numericSearch(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function check(ok){if(!ok)throw new Error("numeric search")}
        const data=Array.from({length:131},(_,i)=>i+0.5);
        for(let i=0;i<data.length;i++) {
            check(data.indexOf(i+0.5)===i && data.lastIndexOf(i+0.5)===i);
            check(data.indexOf(i+0.5,i+1)===-1 && data.includes(i+0.5,i-131));
        }
        data[35]=-0;data[77]=NaN;
        check(data.indexOf(0)===35 && data.lastIndexOf(+0)===35);
        check(data.includes(NaN) && data.indexOf(NaN)===-1);
        data[90]=new Float64Array([1234])[0];
        check(data.indexOf(1234)===90 && data.lastIndexOf(1234)===90);
        check(data.lastIndexOf(1.5,-200)===-1 && data.indexOf(1.5,Infinity)===-1);
        let hits=0;
        const proto=Object.create(Array.prototype);
        Object.defineProperty(proto,"64",{get(){hits++;return 42}});
        Object.setPrototypeOf(data,proto);
        delete data[64];
        check(data.indexOf(42)===64 && data.lastIndexOf(42)===64 && hits===2);
        check(data.includes(42,65)===false && hits===2);
        const shortened=[1,2,3];
        check(shortened.lastIndexOf(1,{valueOf(){shortened.length=1;return 2}})===0);
        const literal=()=>[1,2,3,4,5,6];
        const a=literal(), b=literal();
        check(a.pop()===6 && a.length===5 && b[5]===6);
        const fixed=Object.freeze([1,2]);
        let threw=false;
        try{fixed.pop()}catch(e){threw=e instanceof TypeError}
        check(threw && fixed.length===2);

        const rows=Array.from({length:129},(_,value)=>({value}));
        const bound=110;
        check(rows.find(r=>r.value>bound)===rows[111]);
        check(rows.findLast(r=>r.value<=bound)===rows[110]);
        check(rows.findLastIndex(r=>r.value===0)===0);
        check(rows.findIndex(r=>r.value>=129)===-1 && rows.every(r=>r.value>=0));
        rows[73].value=-0;
        rows[74].value=NaN;
        check(rows.findLastIndex(r=>r.value==0)===73);
        check(!rows.every(r=>r.value>=0) && rows.some(r=>r.value!==0));
        let reads=0;
        rows[100]={get value(){reads++;return 100}};
        check(rows.find(r=>r.value===70)===rows[70] && reads===0);
        check(rows.findLastIndex(r=>r.value<104)===103 && reads===0);
        check(rows.findIndex(r=>r.value===100)===100 && reads===1);
        rows[72].value="72";
        check(rows.some(r=>r.value==72) && !rows.some(r=>r.value===72));
        delete rows[1];
        check(rows.every(r=>r.value!==1));
        threw=false;
        try{rows.findIndex(r=>r.value===3)}catch(e){threw=e instanceof TypeError}
        check(threw);
    )JS");
}

void argumentLifetimes(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    Context other(std::cout, options);
    auto held = ctx.makeNumber(-0.);
    const auto sum = ctx.evaluateScript("(...args)=>args.reduce((n,v)=>n+v,0)");
    for (size_t n : {0, 1, 2, 3, 4, 5, 12}) {
        std::vector<Handle> input;
        for (size_t i = 0; i < n; ++i)
            input.push_back(ctx.makeNumber(i + 1));
        const auto expected = n * (n + 1) / 2;
        auto callback = ctx.makeFunction(
            u"sum", 0, input,
            [&](const auto &, std::span<const Handle> args, std::span<const Handle> data) {
                input.clear();
                ctx.collectGarbage();
                check(args.size() == n && data.size() == n, "callback argument count");
                for (size_t i = 0; i < n; ++i)
                    check(args[i].asNumber() == i + 1 && data[i].asNumber() == i + 1, "callback pins");
                return ctx.call(sum, args);
            });
        auto saved = ctx.call(callback, input);
        ctx.collectGarbage();
        for (int i = 0; i < 32; ++i)
            ctx.makeNumber(i);
        check(saved.asNumber() == expected && std::signbit(held.asNumber()), "number handles");
        input.assign(n, ctx.makeNumber(1));
        input.push_back(other.makeNumber(2));
        expect<rockjs::Error>([&] { ctx.call(sum, input); }, "foreign argument");
    }
}

void storage(rockjs::RunOptions options) {
    options.memoryLimit = 4 << 20;
    Context ctx(std::cout, options);
    ctx.run("let cache = Array.from({length:32768},(_,i)=>i)");
    ctx.collectGarbage();
    const auto before = ctx.memoryUsage();
    ctx.run("while(cache.length>8) cache.pop()");
    ctx.collectGarbage();
    check(before.heap.denseElements > ctx.memoryUsage().heap.denseElements + 200000 &&
              ctx.evaluateScript("cache[7]").asNumber() == 7,
          "release popped storage");
    ctx.run("cache=Array.from({length:32768},(_,i)=>i); cache.length=8");
    ctx.collectGarbage();
    auto after = ctx.memoryUsage();
    check(before.heap.denseElements > after.heap.denseElements + 200000 &&
              before.allocatedBytes > after.allocatedBytes + 200000,
          "release truncated storage");
    ctx.run(R"JS(
        cache.length=32768;
        cache.fill(3,8);
        Object.defineProperty(cache,5,{configurable:false,value:17});
        if(Reflect.set(cache,"length",0) || cache.length!==6 || cache[5]!==17)
            throw new Error("partial truncation");
        cache=Array.from({length:16384},(_,i)=>({i}));
        cache.length=2;
        cache.push({i:3});
        const edges=new WeakMap(), roots=[];
        for(let i=0;i<1024;++i) {
            const key={i}, mid={}, tail={i:i+1,key};
            roots.push(key);
            edges.set(mid,tail);
            edges.set(key,mid);
        }
        let chain=roots;
        for(let i=0;i<2000;i++) chain=[chain];
        roots.push(chain);
    )JS");
    for (int i = 0; i < 5; ++i)
        ctx.collectGarbage();
    check(ctx.evaluateScript("cache[1].i+cache[2].i").asNumber() == 4, "inline after trim");
    check(ctx.evaluateScript("roots.slice(0,-1).every(k=>edges.get(edges.get(k)).key===k)").asBoolean(),
          "weak keys in cycles");
    ctx.run("roots.length=0; chain=null; cache=null;");
    ctx.collectGarbage();
    check(ctx.memoryUsage().heap.objects.cells < 1024, "reclaim weak cycles");
}

void compactInputs(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    for (size_t n : {7, 15, 16, 17, 31, 32, 33, 255, 256, 257, 4097}) {
        std::u16string units(n, 0);
        for (size_t i = 0; i < n; ++i)
            units[i] = char16_t(i & 255);
        check(ctx.makeString(units).asString() == units, "all Latin-1 byte values survive narrowing");
        std::u16string ascii(n, 0);
        std::string expected(n, 0);
        for (size_t i = 0; i < n; ++i) {
            ascii[i] = char16_t(i & 127);
            expected[i] = static_cast<char>(ascii[i]);
        }
        check(ctx.toUtf8(ctx.makeString(ascii)) == expected, "ASCII byte blocks and embedded zeros");
        for (size_t index : {size_t(0), n / 2, n - 1}) {
            const auto saved = units[index];
            units[index] = 0x100;
            check(ctx.makeString(units).asString() == units, "a wide character prevents narrowing");
            units[index] = saved;
        }
    }
    check(ctx.evaluateScript(R"JS((() => {
        const narrow = "\x00\x7f\x80\xff@*_+-./";
        const wide = narrow + "\u0100\u1234\ud800\udfff";
        const bytes = "%00%7F%80%FF@*_+-./";
        if (escape(narrow) !== bytes || unescape(bytes) !== narrow ||
            escape(wide) !== bytes + "%u0100%u1234%uD800%uDFFF" || unescape(escape(wide)) !== wide)
            return false;
        for (const r of ["\x80", "\xff", "\u0100", "\x00\xff", "\u1234\xff"]) {
            if (new Uint8Array([1,2]).join(r) !== "1" + r + "2") return false;
            if ("aba".replace(/a/g, r) !== r + "b" + r) return false;
            if ("ab".replace(/(a)/, r + "$1") !== r + "ab") return false;
        }
        return true;
    })())JS").asBoolean(), "percent escapes, typed array joins and short regexp replacements preserve code units");
    check(ctx.evaluateScript(R"JS((() => {
        if (!/[\D]/.test("Z") || /[\D]/.test("7") || !/[\W]/u.test("😀")) return false;
        const literal = new RegExp("ab".repeat(40));
        if (literal.source !== "ab".repeat(40)) return false;
        for (const n of [3, 40]) {
            const re = new RegExp("^" + "(a)".repeat(n) + "(b|bc)d$");
            const m = re.exec("a".repeat(n) + "bcd");
            if (!m || m[n] !== "a" || m[n+1] !== "bc") return false;
        }
        return true;
    })())JS").asBoolean(), "ASCII pattern and compact and wide capture rollback");
    for (size_t n : {0, 1, 8, 9, 16, 17, 22, 23, 127, 128, 255, 256, 257, 2048}) {
        std::u16string input(n, u'ÿ');
        auto copy = ctx.makeString(input);
        auto bytes = ctx.makeUtf8String(std::string(n, 'x'));
        auto json = ctx.parseJson("\"" + std::string(n, 'a') + "\"");
        input.assign(n, u'Z');
        ctx.collectGarbage();
        check(copy.asString() == std::u16string(n, u'ÿ') &&
                  bytes.asString() == std::u16string(n, u'x') &&
                  json.asString() == std::u16string(n, u'a'),
              "string lifetime and storage boundaries");
    }
    // Compare with the same number of live slots in a pre-sized array.
    // The slot size can differ between compact and wide builds.
    ctx.collectGarbage();
    const auto baseline = ctx.memoryUsage().heap.denseElements;
    auto exact = ctx.evaluateScript("Array.from({length:12500},(_,i)=>i)");
    ctx.collectGarbage();
    const auto sized = ctx.memoryUsage().heap.denseElements;
    {
        auto values = ctx.parseJson(ctx.toUtf8(ctx.stringifyJson(exact)));
        ctx.collectGarbage();
        check(ctx.memoryUsage().heap.denseElements - sized <= (sized - baseline) * 5 / 4 &&
                  ctx.getPropertyAtIndex(values, 12499).asNumber() == 12499,
              "compact completed JSON array");
    }
    auto parsed = ctx.parseJson(R"({"é":"世界","escaped":"\u00e9\u0000\uD83D\uDE03"})");
    check(ctx.getProperty(parsed, u"é").asString() == u"世界" &&
              ctx.getProperty(parsed, u"escaped").asString() == std::u16string(u"é\0😃", 4),
          "host UTF-8 JSON");
    ctx.run(R"JS(
        function verify(b,m) { if(!b)throw new Error(m); }
        const latin='[{"école":"Été en août","v":"a\\n\\u4e16ÿ","n":-0,"ÿ":1,"\\u00ff":2}]';
        const item=JSON.parse(latin)[0];
        verify(item.école==="Été en août" && item.v==="a\n世ÿ" && item.ÿ===2 && Object.is(item.n,-0),"Latin JSON");
        for (const bad of ['["ééééééééééé\u0000"]','{"naïve":ÿ}', '["ééééééééé\\u0zz0"]','["Café sans fin']) {
            let caught=false;
            try { JSON.parse(bad); } catch(e) {caught=e instanceof SyntaxError}
            verify(caught,"invalid Latin JSON");
        }
        const deep=JSON.parse("[".repeat(90)+"["+("1,".repeat(2499))+"7]"+"]".repeat(90));
        let list=deep;
        for(let i=0;i<90;i++)list=list[0];
        list.push(8);
        verify(list.length===2501 && list[2499]===7 && list[2500]===8,"grown after parse");
        const kept=Array.from({length:10000},(_,i)=>i).filter(x=>x<6000);
        kept.push({value:17});
        const numbers=Array.from({length:8193},(_,i)=>i+0.5);
        for (const i of [7,8,255,256,4095,4096,8192])
            numbers[i]={i,tag:"alive"+i,big:10n**35n+BigInt(i),key:Symbol("k")};
        const k=Symbol(), obj={}, a=[obj,null,,false,undefined,k,obj];
        verify(a.indexOf(k)===5 && a.lastIndexOf(obj,-2)===0 && a.includes(undefined,2),"identity search");
        let effects=0;
        const proto=Object.create(Array.prototype);
        Object.defineProperty(proto,2,{get(){effects++;a[3]=obj;return true}});
        Object.setPrototypeOf(a,proto);
        verify(a.indexOf(obj,1)===3 && a.lastIndexOf(true)===2 && effects===2,"search accessor");
        verify(a.indexOf(undefined)===4 && a.includes(null) && !a.includes(Symbol()),"search after hole");
    )JS");
    ctx.collectGarbage();
    ctx.run(R"JS(
        verify(kept.length===6001 && kept[5999]===5999 && kept[6000].value===17,"grown after filter");
        for(const i of [7,8,255,256,4095,4096,8192]) {
            const o=numbers[i];
            verify(o.i===i && o.tag==="alive"+i && o.big===10n**35n+BigInt(i) && o.key.description==="k",
                   "mixed numeric range survived collection");
        }
    )JS");
}

void queueAndSearch(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function check(b,m) { if(!b)throw new Error(m); }
        function sequence(n) { return Array.from({length:n},(_,i)=>i); }
        function literal(){return [0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15];}
        function trim(a,k) { while (a.length>k) a.pop(); return a.length; }
        function take(a,k) { while (a.length>=k) { a.shift(); } return a[0]; }
        function drain(a) { while(a.length) a.shift(); }
        for (const n of [1,2,3,4,5,8,15,16,63,64,65,1024]) {
            const a=sequence(n);
            for(let i=0;i<n*3+7;i++) {
                const item=a.shift();
                check(item===i%n,"rotate");
                a.push(item);
            }
            const copy=a.slice();
            const prefix=a.splice(0,Math.min(n,7));
            a.unshift(...prefix);
            check(a.join()===copy.join(),"prefix");
            drain(a);
            a.push(5);
            check(a[0]===5 && a.length===1,"drain and refill");
        }
        for(let i=0;i<16;i++){
            const a=literal();
            a.shift();
            const b=a.slice(1,-1);
            b.shift(); b[1]=123; a[3]=70;
            check(a[0]===1 && a[3]===70 && b[0]===3 && b[1]===123 && literal()[4]===4,"literal ranges");
            check(trim(a,3.7)===3 && take(literal(),3.2)===13,"fractional limits");
        }
        function left(a,k){let n=0;while(a.length>k)n+=a.shift();return n}
        function right(a,k){let n=0;while(a.length>=k)n+=a.pop();return n}
        function rotate(a,start,end){
            let i=start;
            for(;i<end;++i)a.push(a.shift());
            return i;
        }
        for(const size of [1,3,4,8,9,64,257,1024]) {
            for(const times of [0,1,8,11,19,size,2*size+3]){
                const a=sequence(size);
                check(rotate(a,4,4+times)===4+times,"rotate index");
                for(let i=0;i<size;++i)check(a[i]===(i+times)%size,"rotate order");
            }
            const a=sequence(size), b=sequence(size);
            const limit=Math.floor(size/3), removed=size-limit;
            check(left(a,limit+0.25)===removed*(removed-1)/2 && a.length===limit,"consume front");
            check(right(b,limit+0.25)===(size-1+limit)*removed/2 && b.length===limit,"consume back");
        }
        const empty=[];
        rotate(empty,0,10);
        check(empty.length===1 && empty[0]===undefined,"shift empty");
        const pos=literal();
        rotate(pos,0,19);
        check(pos[0]===3 && pos[15]===2 && literal()[0]===0,"rotate shared literal");
        const sparse=literal();
        delete sparse[2];
        rotate(sparse,0,9);
        check(Object.hasOwn(sparse,9) && sparse[9]===undefined,"rotate hole");
        const labels=literal();
        labels[13]="A";
        check(left(labels,0)==="78A1415" && !labels.length,"late string in sum");
        const guarded=literal();
        function consumeChangingLimit(a) {let n=0;while(a.length>n)n+=a.shift();return n}
        check(consumeChangingLimit(guarded)===15 && guarded.length===10 && guarded[0]===6,"accumulator bound");
        let moves=0;
        const special=literal();
        special.shift=function(){moves++;return Array.prototype.shift.call(this)};
        rotate(special,0,17);
        check(moves===17 && special[0]===1,"custom rotate");
        check(left(special,0)===120 && moves===33,"custom consume");
        const abrupt=literal();
        let seen=0;
        Object.defineProperty(abrupt,3,{get(){seen++;throw 11},configurable:true});
        try {right(abrupt,1)} catch(e){check(e===11,"abrupt pop")}
        check(seen===1 && abrupt.length===4,"pop throw order");
        const immutable=Object.freeze(literal());
        let readonly=false;
        try {rotate(immutable,0,16)} catch(e){readonly=e instanceof TypeError}
        check(readonly && immutable[0]===0,"frozen rotation");
        const scan=sequence(128);
        scan[2]=-0;scan[10]=NaN;
        const high=126, low=4;
        check(scan.findIndex(v=>v===-0)===0 && Object.is(scan.findLast(v=>v===0),-0),"zero predicate");
        check(scan.some(v=>v>high) && !scan.every(v=>v>=0) && scan.findIndex(v=>v!=v)===10,"nan");
        check(scan.findLastIndex(v=>v<low)===3 && scan.findIndex(v=>v>=high)===126,"bounds");
        check(scan.findIndex(v=>v<=low)===0 && scan.every(v=>v!==999),"not equal");
        const delayed=sequence(64);
        let reads=0;
        Object.defineProperty(delayed,50,{get(){reads++;return 1}});
        check(delayed.find(v=>v>31)===32 && !reads,"early predicate");
        check(delayed.findLastIndex(v=>v<3)===50 && reads===1,"reverse getter");
        const absent=sequence(64);
        delete absent[50];
        check(absent.every(v=>v>=0) && absent.findIndex(v=>v!=v)===-1,"skipped hole");
        Object.setPrototypeOf(absent,{__proto__:Array.prototype,get 50(){reads++;return -1}});
        check(absent.some(v=>v<0) && reads===2,"inherited predicate");
        const coerce=sequence(64);
        coerce[58]={valueOf(){reads++;return 99}};
        check(coerce.findIndex(v=>v>70)===58 && reads===3,"late number coercion");
        const holey=literal();
        delete holey[0]; delete holey[3]; delete holey[5];
        check(holey.shift()===undefined && !(2 in holey),"shift holes");
        const prefix=holey.splice(0,4);
        check(!(2 in prefix) && !(0 in holey) && holey[1]===6,"splice holes");
        holey.unshift("x","y");
        check(!(2 in holey) && holey[3]===6,"reuse front holes");
        const inherited=[,37];
        const receiver=literal();
        delete receiver[1];
        Object.setPrototypeOf(receiver,inherited);
        check(receiver.shift()===0 && Object.hasOwn(receiver,0) && receiver[0]===37,"inherited item");
        let calls=0;
        const custom=literal();
        custom.pop=function(){calls++; return Array.prototype.pop.call(this)};
        check(trim(custom,5)===5 && calls===11,"custom pop");
        const proxy=new Proxy(literal(),{get(o,k,r){if(k==="shift")calls++;return Reflect.get(o,k,r)}});
        check(take(proxy,3)===14 && calls===25,"proxy shift");
        const limit={valueOf(){calls++;return 6}};
        check(trim(literal(),limit)===6 && calls===36,"bound conversion");
        const accessor=literal();
        Object.defineProperty(accessor,"15",{get(){calls++;return 15},configurable:true});
        check(trim(accessor,1)===1 && calls===37,"indexed getter");
        for(const a of [Object.freeze(literal()),Object.defineProperty(literal(),"length",{writable:false})]){
            let caught=false;
            try {trim(a,1)} catch(e){caught=e instanceof TypeError}
            check(caught && a.length===16,"read-only length");
        }
        const species=literal();
        species.constructor={[Symbol.species]:class extends Array{}};
        const cut=species.splice(0,4);
        check(cut instanceof species.constructor[Symbol.species] && cut[3]===3 && species[0]===4,"species");
        const key={}, values=sequence(33);
        values[18]=key; values[22]=key; values[24]="a".repeat(250)+"€";
        values[7]="前"; values[9]="后";
        check(values.indexOf(key,1)===18 && values.lastIndexOf(key,-1)===22 && values.includes(key,19),"identity");
        check(values.indexOf("a".repeat(125).repeat(2)+"€")===24 && values.lastIndexOf("前")===7,"string equality");
        delete values[8];
        Object.setPrototypeOf(values,{__proto__:Array.prototype,get 8(){return key}});
        check(values.indexOf(key)===8 && values.lastIndexOf(key,17)===8,"observable hole");
        const mixed=Array.from({length:4096},(_,i)=>i%2===0 ? null : false);
        for(let i=0;i<16;i++) mixed[256*i+128+i]={id:i,tag:"row"+i};
        const queued=Array.from({length:8192},(_,i)=>({id:i}));
        queued.splice(0,1234);
    )JS");
    ctx.collectGarbage();
    const auto start = ctx.memoryUsage().heap.denseElements;
    auto ring = ctx.evaluateScript("const ring=sequence(4096); ring");
    auto shift = ctx.getProperty(ring, u"shift");
    auto push = ctx.getProperty(ring, u"push");
    auto rotate = [&](const Handle &array) {
        auto item = ctx.call(shift, {}, &array);
        return ctx.call(push, {&item, 1}, &array).asNumber();
    };
    rotate(ctx.evaluateScript("[1,2,3]"));
    ctx.collectGarbage();
    // Optional capacity must not turn a size-preserving edit into an OOM.
    ctx.setMemoryLimit(ctx.memoryUsage().allocatedBytes + 128);
    check(rotate(ring) == 4096, "rotation under memory pressure");
    ctx.setMemoryLimit(options.memoryLimit);
    const auto exact = ctx.memoryUsage().heap.denseElements;
    ctx.run("for (let i=1;i<8192;i++) ring.push(ring.shift()); check(ring[0]===0,'rotated')");
    ctx.collectGarbage();
    check(ctx.memoryUsage().heap.denseElements <= exact + (exact - start) / 32, "excess queue slack");
    auto before = ctx.memoryUsage().heap.denseElements;
    ctx.run(R"JS(
        for(let i=0;i<16;i++) check(mixed[256*i+128+i].tag==="row"+i,"mixed GC block");
        check(queued[0].id===1234 && queued[6957].id===8191,"roots after shift");
        queued.push({id:8192});
        queued.splice(0,6956);
        check(queued[2].id===8192,"roots after compact");
    )JS");
    ctx.collectGarbage();
    check(ctx.memoryUsage().heap.denseElements + 32000 < before, "queue backing not released");
    ctx.run("check(queued[0].id===8190 && queued[2].id===8192,'inline roots')");
}

void directReads(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    auto record = ctx.evaluateScript("const row={id:3, name:'é'}; row");
    auto key = ctx.makeString(u"id");
    auto job = ctx.evaluateScript("()=>++row.id");
    auto name = ctx.getProperty(record, u"name");
    auto rows = ctx.evaluateScript("[row,4]");
    for (int i = 0; i < 4; ++i)
        check(ctx.ownPropertyKeys(record).size() == 2, "repeated keys");
    ctx.enqueueJob(job);
    auto old = ctx.getProperty(record, u"id");
    check(old.asNumber() == 3 && !ctx.hasPendingJobs(), "job ordering");
    ctx.enqueueJob(job);
    check(ctx.getPropertyByKey(record, key).asNumber() == 4 && !ctx.hasPendingJobs(), "key job");
    ctx.enqueueJob(job);
    check(ctx.getPropertyAtIndex(rows, 1).asNumber() == 4 && !ctx.hasPendingJobs(), "index job");
    ctx.enqueueJob(job);
    check(ctx.toUtf8(name) == "é" && !ctx.hasPendingJobs(), "string job");
    ctx.enqueueJob(job);
    check(ctx.ownPropertyKeys(record).size() == 2 && !ctx.hasPendingJobs(), "keys job");
    check(ctx.getProperty(record, u"id").asNumber() == 8 && old.asNumber() == 3, "held number");
    auto text = ctx.evaluateScript("'文字é💡'.repeat(4096)");
    auto split = ctx.evaluateScript(R"('\udc00\ud800'.repeat(257))");
    ctx.collectGarbage();
    const auto bytes = ctx.memoryUsage().allocatedBytes;
    check(ctx.toUtf8(text).size() == 49152 &&
              ctx.toUtf8(text, rockjs::StringEncoding::Cesu8).size() == 57344 &&
              ctx.memoryUsage().allocatedBytes == bytes,
          "export without widening repeated strings");
    check(ctx.toUtf8(split).size() == 1030 &&
              ctx.toUtf8(split, rockjs::StringEncoding::Cesu8).size() == 1542,
          "surrogates across repeats");
    Context other(std::cout, options);
    auto foreign = other.makeString(u"id");
    expect<rockjs::Error>([&] { ctx.getPropertyByKey(record, foreign); }, "foreign key");
    expect<rockjs::Error>([&] { ctx.toUtf8(foreign); }, "foreign text");

    std::atomic<bool> stop = false;
    options.interruptFlag = &stop;
    options.drainJobs = false;
    Context watched(std::cout, options);
    auto item = watched.evaluateScript("const item={n:1}; item");
    auto property = watched.makeString(u"n");
    auto list = watched.evaluateScript("[item]");
    watched.enqueueJob(watched.evaluateScript("()=>item.n++"));
    check(watched.getProperty(item, u"n").asNumber() == 1 && watched.hasPendingJobs(), "manual job");
    stop = true;
    expect<rockjs::HostInterrupt>([&] { watched.getProperty(item, u"n"); }, "interrupted field");
    expect<rockjs::HostInterrupt>([&] { watched.getPropertyByKey(item, property); }, "interrupted key");
    expect<rockjs::HostInterrupt>([&] { watched.getPropertyAtIndex(list, 0); }, "interrupted index");
    expect<rockjs::HostInterrupt>([&] { watched.toUtf8(property); }, "interrupted text");
    stop = false;
    check(watched.executePendingJob() && watched.getPropertyByKey(item, property).asNumber() == 2,
          "manual job recovery");
}

void cyclicReadsAndSorting(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function check(b,m){if(!b) throw new Error(m)}
        function sum(target,keys,start,end,initial){
            let total=initial;
            for(let i=start;i<end;i++) total+=target[keys[i%3]];
            return total;
        }
        const names=["cost","rate","qty"], row={cost:2,rate:3,qty:4};
        check(sum(row,names,1,102,0)===304,"shifted cycle");
        row.rate=-2;
        check(sum(row,names,0,300,0)===400,"changed field");
        check(sum([1e20,-1e20,1],[0,1,2],0,300,0)===1,"addition order");
        check(Object.is(sum([-0],[0,0,0],0,300,-0),-0),"negative zero");
        check(sum({cost:1,rate:2,qty:"x"},names,0,9,0)==="3x12x12x","string fallback");
        let hits=0;
        const withGetter={cost:1,rate:2,get qty(){return ++hits}};
        check(sum(withGetter,names,0,30,0)===85 && hits===10,"getter fallback");
        hits=0;
        const proxy=new Proxy(row,{get(t,k){hits++;return t[k]}});
        check(sum(proxy,names,0,30,0)===40 && hits===30,"proxy fallback");
        const inherited=["cost",,"qty"];
        Object.setPrototypeOf(inherited,{get 1(){hits++;return "rate"}});
        check(sum(row,inherited,0,30,0)===40 && hits===40,"key hole");
        const sparse=[1,,3];
        Object.setPrototypeOf(sparse,{get 1(){hits++;return 2}});
        check(sum(sparse,[0,1,2],0,30,0)===60 && hits===50,"value hole");
        const key={toString(){hits++;return "cost"}};
        check(sum(row,["cost","rate",key],0,30,0)===20 && hits===60,"coercion");
        const dynamic=["cost","rate","qty"];
        Object.defineProperty(dynamic,2,{get(){dynamic[0]="rate";return "qty"}});
        check(sum(row,dynamic,0,30,0)===4,"live keys");

        for (const length of [255,256,513,2048]) {
            for (const base of [-2147483648,-129,2147483647-256]) {
                const values=Array.from({length},(_,i)=>base+((i*71)%257));
                const expected=values.slice().sort((x,y)=>x===y?0:x<y?-1:1);
                values.sort((x,y)=>x-y);
                for(let i=0;i<length;i++) check(values[i]===expected[i],"ascending");
                values.sort((x,y)=>y-x);
                for(let i=0;i<length;i++) check(values[i]===expected[length-i-1],"descending");
            }
        }
        const array=Array.from({length:1024},(_,i)=>[1,-0,0,-1][i%4]);
        array.sort((a,b)=>a-b);
        for(let i=256;i<768;i++) check(Object.is(array[i], i%2?0:-0),"stable zeros");
        array[0]=2147483647; array[1]=-2147483648; array[2]=0.5;
        array.sort((a,b)=>a-b);
        check(array[0]===-2147483648 && array[1023]===2147483647,"wide range");
    )JS");
}

void recordIteration(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function check(b,m){if(!b) throw new Error(m)}
        function total(rows){let n=0;for(const row of rows) n+=row.qty*row.price;return n}
        function column(rows,key){let n=0;for(let row of rows) n+=row[key];return n}
        function apply(rows,keys) {
            let n=0;
            for(const row of rows) {
                row[keys[0]]=row[keys[0]]+row[keys[1]];
                n+=row[keys[0]];
            }
            return n;
        }
        function update(rows) {
            "use strict";
            let n=0;
            for(let row of rows){row.qty=row.qty-row.price;n+=row.qty}
            return n;
        }
        const make=()=>Array.from({length:32},(_,i)=>({qty:i,price:2}));
        const keys=["qty","price"], rows=make();
        // The product in the second row rounds to one before addition.
        const rounded=make();
        for(const row of rounded)row.qty=0;
        rounded[0].qty=-1; rounded[0].price=1;
        rounded[1].qty=1+2**-27; rounded[1].price=1-2**-27;
        check(Object.is(total(rounded),0),"separate product rounding");
        check(total(rows)===992 && column(rows,"price")===64,"plain fields");
        check(apply(rows,keys)===560 && column(rows,"qty")===560 && update(rows)===496,"write");
        const shared=rows[0];
        check(apply(Array(16).fill(shared),keys)===272 && shared.qty===32,"aliased row");
        const alias=make();
        check(apply(alias,["qty","qty"])===992 && alias[31].qty===62,"aliased fields");
        let hits=0;
        const mixed=make();
        Object.defineProperty(mixed[30],"price",{get(){hits++;return 4}});
        check(apply(mixed,keys)===562 && hits===1 && mixed[0].qty===2,"late getter");
        const read=make();
        read[31].qty="3";
        check(column(read,"qty")==="4653","late coercion");
        let writes=0;
        const proxied=make();
        proxied[29]=new Proxy(proxied[29],{set(t,k,v){writes++;t[k]=v;return true}});
        check(update(proxied)===432 && writes===1 && proxied[1].qty===-1,"late proxy");
        const forwarding={
            get(t,k){return t[k]},
            set(t,k,v){t[k]=v;return true}
        };
        const wrap=a=>a.map(v=>new Proxy(v,forwarding));
        const original=make(), list=wrap(original);
        check(total(list)===992 && apply(list,keys)===560 && original[31].qty===33,"forwarded rows");
        const readTrap=forwarding.get, writeTrap=forwarding.set;
        let reads=0;
        forwarding.get=(o,k)=>{reads++;return o[k]};
        check(total(list)===1120 && reads===64,"changed read handler");
        forwarding.get=readTrap;
        writes=0;
        forwarding.set=(o,k,v)=>{writes++;o[k]=v;return true};
        check(update(list)===496 && writes===32,"changed write handler");
        forwarding.set=writeTrap;
        const partial=make(), batch=wrap(partial);
        const revoked=Proxy.revocable(partial[29],forwarding);
        batch[29]=revoked.proxy;
        revoked.revoke();
        let failed=false;
        try{apply(batch,keys)}catch(e){failed=e instanceof TypeError}
        check(failed && partial[0].qty===2 && partial[28].qty===30 && partial[30].qty===30,"late revoke");
        const diverse=wrap(make());
        reads=0;
        diverse[25]=new Proxy({qty:25,price:2},{get get(){++reads;return readTrap}});
        check(total(diverse)===992 && reads===2,"different handler");
        const observed=make();
        Object.defineProperty(observed[31],"price",{get(){++reads;return 4}});
        check(total(wrap(observed))===1054 && reads===3,"forwarded accessor");
        const frozen=make();
        Object.freeze(frozen[29]);
        let threw=false;
        try {update(frozen)} catch(e){threw=e instanceof TypeError}
        check(threw && frozen[0].qty===-2 && frozen[30].qty===30,"readonly field");
        const inherited=make();
        inherited[30]=Object.create({qty:30,price:2});
        check(total(inherited)===992 && apply(inherited,keys)===560,"prototype");
        const custom=make();
        custom[Symbol.iterator]=function*(){yield this[2];yield this[5]};
        check(total(custom)===14,"custom iterator");
        const modified=make(), tricky=["qty","price"];
        Object.defineProperty(tricky,1,{get(){hits++;return "price"}});
        hits=0;
        check(apply(modified,tricky)===560 && hits===32,"key accessor");
        hits=0;
        const dynamic={toString(){hits++;return "qty"}};
        check(column(make(),dynamic)===496 && hits===32,"key conversion");
        function invalid(rows) {
            const n=0;
            for(const row of rows) n+=row.qty;
        }
        threw=false;
        try {invalid(rows)} catch(e){threw=e instanceof TypeError}
        check(threw,"constant accumulator");
        function tdz(rows) {
            for(const row of rows) n+=row.qty;
            let n;
        }
        threw=false;
        try {tdz(rows)} catch(e){threw=e instanceof ReferenceError}
        check(threw,"uninitialized accumulator");
        const values=make();
        values[1].qty=Infinity;values[2].qty=-Infinity;
        check(Number.isNaN(total(values)),"non-finite sum");
        const fractional=make();
        fractional[0].price=-Infinity;
        function divide(a){
            let n=0;
            for(let row of a){row.qty=row.qty/row.price;n+=row.qty}
            return n;
        }
        check(divide(fractional)===248 && Object.is(fractional[0].qty,-0),"signed zero");
    )JS");
}

void stringBatches(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function check(b,m){if(!b)throw new Error(m)}
        function tag(prefix,value){return prefix+value+" items"}
        function bytes(prefix,value){return prefix+value+"é\x00"}
        function wide(prefix,value){return prefix+value+"🎨中"}
        function branch(prefix,n,on){return (on?prefix+n:"off")+" items"}
        const values=[NaN,-Infinity,-0,1e-8,1e21,0,123,"","café","水","🙂","\udc00","x".repeat(99)];
        for(const prefix of ["","abc","µÿ","水","a".repeat(89),"é".repeat(90),"😀".repeat(48)]){
            for(const v of values) {
                const expected=prefix.concat(String(v));
                check(tag(prefix,v)===expected.concat(" items"),"joined suffix");
                check(bytes(prefix,v)===expected.concat("é\x00"),"Latin-1 suffix");
                check(wide(prefix,v)===expected.concat("🎨中"),"Unicode suffix");
                check(branch(prefix,v,true)===tag(prefix,v) && branch(prefix,v,false)==="off items","branch");
            }
        }
        let calls=0;
        check(tag("n",{valueOf(){calls++;return 5}})==="n5 items" && calls===1,"coercion count");
        let threw=false;
        try{tag("n",Symbol("not text"))}catch(e){threw=e instanceof TypeError}
        check(threw,"symbol conversion");
        const labels=[];
        function fill(base) {
            for(let i=0;i<5000;i++)labels[i]="prefix "+(base+i%1200)+" items";
        }
        function verify(base){
            for(let i=0;i<labels.length;i++)
                check(labels[i]===["prefix ",base+i%1200," items"].join(""),"label after collection");
        }
        fill(0);
    )JS");
    ctx.collectGarbage();
    ctx.setGCThreshold(8192);
    ctx.run("verify(0);fill(3000);verify(3000)");
    auto first = ctx.makeUtf8String("abc");
    for (int i = 0; i < 3; ++i) {
        const auto reused = ctx.makeUtf8String("abc");
        check(first.asString() == u"abc" && ctx.toUtf8(reused) == "abc", "host reuse");
        auto next = ctx.makeUtf8String("abd");
        check(ctx.toUtf8(next) == "abd" && ctx.toUtf8(reused) == "abc", "changed host input");
        check(ctx.toUtf8(ctx.makeUtf8String("水")) == "水", "multibyte host input");
        std::string raw("a\0c", 3);
        auto copy = ctx.makeUtf8String(raw);
        raw[2] = 'b';
        check(ctx.toUtf8(copy) == std::string("a\0c", 3) && ctx.toUtf8(ctx.makeUtf8String(raw)) == raw,
              "borrowed host bytes");
        ctx.collectGarbage();
    }
    auto mixed = ctx.evaluateScript("['a\\x00b','\\u00ff\\u00e9','中文','\\ud800\\udc00']");
    for (int round = 0; round < 3; ++round) {
        check(ctx.toUtf8(ctx.getPropertyAtIndex(mixed, 0)) == std::string("a\0b", 3), "ASCII null");
        check(ctx.toUtf8(ctx.getPropertyAtIndex(mixed, 1)) == "ÿé", "Latin-1 output");
        check(ctx.toUtf8(ctx.getPropertyAtIndex(mixed, 2)) == "中文", "Unicode output");
        const auto pair = ctx.getPropertyAtIndex(mixed, 3);
        check(ctx.toUtf8(pair).size() == 4 &&
                  ctx.toUtf8(pair, rockjs::StringEncoding::Cesu8).size() == 6,
              "UTF-8 and CESU-8");
        ctx.collectGarbage();
    }
}

void repeatedJson(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    ctx.run(R"JS(
        function check(b,m){if(!b) throw new Error(m)}
        const label='cat\n"'+String.fromCharCode(0)+'\\'+'a'.repeat(90);
        const wide='水🙂\ud800'+label, latin="é".repeat(64);
        const rows=Array.from({length:500},(_,i)=>({
            a:label,b:"item-0"+(i%10)+"-A",c:i%3?latin:wide,d:label
        }));
        const encoded=JSON.stringify(rows);
        const decoded=JSON.parse(encoded);
        check(JSON.stringify(decoded)===encoded,"quote cache after widening");
        for (let i=0;i<rows.length;++i) {
            const row=decoded[i];
            check(row.a===label && row.b===rows[i].b && row.c===rows[i].c && row.d===label,"label");
        }
        for(let n=0;n<145;n++) {
            const s="x".repeat(n), t=s+"\\\t", u=s+'é"水';
            const parts=[s,t,t,s,u,u,s,t];
            const parsed=JSON.parse(JSON.stringify(parts));
            for(let i=0;i<parts.length;i++) check(parsed[i]===parts[i],"quote boundary");
        }
        const long="水".repeat(240), tail="x".repeat(255);
        const messages=Array.from({length:280},(_,i)=>long+(i%9)+tail);
        messages[54]=messages[55]=tail+"\n"+long;
        messages[56]=messages[57]=tail+"\u0000"+long;
        const serialized=JSON.stringify(messages);
        const restored=JSON.parse(serialized);
        check(restored.every((v,i)=>v===messages[i]),"repeated long tokens");
        for(const n of [0,1,7,8,15,16,31,32,63,64,127,128,129,254,255,256,257,511,512]) {
            const txt="a".repeat(n);
            const row={a:txt,b:long,c:"\n\""+txt,d:"中文",e:txt,f:"\n\""+txt};
            const list=Array(80).fill(row);
            const plain=JSON.stringify(list);
            check(plain===JSON.stringify(list,(k,v)=>v),"buffer boundary");
            check(JSON.parse(plain)[78].c===row.c,"escaped boundary");
        }
        // Cached key spellings, pending fields and nested values can
        // all change independently between successive rows.
        for (const name of ["x", "left", "field09", "状态", "abc\\def", "abc\\deg"]) {
            const nested=Array.from({length:40},(_,i)=>({
                [name]:i, title:"item "+i,
                detail:{[name]:i+1,title:"next",items:[{id:i,ok:true,foo:null}]},
                done:i%2===0, flag:false, empty:null, tail:"🙂", value:i-3
            }));
            const text=JSON.stringify(nested);
            check(JSON.stringify(JSON.parse(text))===text,"nested field buffer");
        }
        const repeated=JSON.parse('[{"a":1,"b":2},{"a":3,"b":{"a":4,"b":5},"c":6,"a":7}]');
        check(repeated[1].a===7 && repeated[1].b.a===4 && repeated[1].c===6,"nested duplicate");
        for (const token of ['{"z":trueX}', '{"y":fals}', '{"x":nul}', '{"a":1,"b":2,"b":}']) {
            try { JSON.parse(token); throw new Error("accepted "+token) }
            catch(e){check(e instanceof SyntaxError,"invalid member")}
        }
        const integers=[0,-0,1,9,10,11,99,100,101,999,1000,1001,9999,10000,10001,
                        12345678,-123456789,2147483647,-2147483648,2147483648,0.25,1e100];
        const numbers=Array.from({length:5000},(_,i)=>integers[i%integers.length]);
        check(JSON.stringify(numbers)==="["+numbers.join(",")+"]","integer formatting");
        const values=JSON.parse('["a\\tb","a\\tb","a\\u0009b","a\\tbc"]',
            function(key,v){return key==="1"?v+"!":v});
        check(values.join("|")==="a\tb|a\tb!|a\tb|a\tbc","escaped reviver");
        let rejected=0;
        for(const bad of ['["a\\tb","a\\tb"x]','["a\\tb","a\\tb','["a\\tb","a\\xb"]']) {
            try { JSON.parse(bad) } catch(e) { if(e instanceof SyntaxError) rejected++; }
        }
        check(rejected===3,"malformed escape reuse");
        for (const token of ["-0","-0.0","999999999999999","1000000000000000",
                             "-12345678901234567890123456789","-12.45e-12","9".repeat(500)]) {
            check(Object.is(JSON.parse(token),Number(token)),"integer scan");
        }
        for (const token of ["00","-01","1.","1e","-","0e-"]) {
            try { JSON.parse(token); throw new Error("accepted "+token) }
            catch(e){check(e instanceof SyntaxError,"number error")}
        }
    )JS");
}

void hostTransitions(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    auto key = ctx.makeString(u"column");
    auto scalar = ctx.makeNumber(42);
    auto first = ctx.makeObject();
    ctx.setProperty(first, u"column", scalar);
    auto second = ctx.makeObject();
    ctx.setProperty(second, u"column", first);
    ctx.setProperty(second, u"label", key);
    ctx.collectGarbage();
    check(ctx.getProperty(ctx.getProperty(second, u"column"), u"column").asNumber() == 42,
          "host transition root");
    auto verify = ctx.evaluateScript(R"JS(
        o => {
            const d=Object.getOwnPropertyDescriptor(o,"column");
            return d.enumerable && d.writable && d.configurable &&
                   Object.keys(o).join(",")==="column,label";
        }
    )JS");
    check(ctx.call(verify, {&second, 1}).asBoolean(), "host transition descriptors");

    ctx.run("Object.defineProperty(Object.prototype,'column',"
            "{configurable:true,set(v){this.saved=v+1}})");
    auto inherited = ctx.makeObject();
    ctx.setProperty(inherited, u"column", scalar);
    check(ctx.getProperty(inherited, u"saved").asNumber() == 43, "new prototype setter");
    ctx.run("Object.defineProperty(Object.prototype,'column',{value:1,writable:false})");
    expect<rockjs::Error>([&] { ctx.setProperty(inherited, u"column", scalar); }, "read-only parent");
    auto blocked = ctx.makeObject();
    expect<rockjs::Error>([&] { ctx.setProperty(blocked, u"column", scalar); }, "blocked transition");
    ctx.run("delete Object.prototype.column");
    ctx.setProperty(blocked, u"column", scalar);
    check(ctx.getPropertyByKey(blocked, key).asNumber() == 42, "restored transition");
    auto closed = ctx.evaluateScript("Object.preventExtensions({})");
    expect<rockjs::Error>([&] { ctx.setProperty(closed, u"column", scalar); }, "not extensible");
    auto proxy = ctx.evaluateScript("new Proxy({},{set(t,k,v){t[k]=v+2;return true}})");
    ctx.setProperty(proxy, u"column", scalar);
    check(ctx.getProperty(proxy, u"column").asNumber() == 44, "proxy transition");

    const std::vector<std::u16string> names{u"",
                                            std::u16string(u"a\0b", 3),
                                            u"列🙂",
                                            std::u16string(128, u'x'),
                                            std::u16string(129, u'y'),
                                            std::u16string(1, char16_t(0xd800)),
                                            u"12"};
    for (const auto &name : names)
        for (int i = 0; i < 2; ++i) {
            auto row = ctx.makeObject();
            ctx.setProperty(row, name, key);
            check(ctx.getProperty(row, name).asString() == u"column", "UTF-16 transition");
            ctx.setProperty(row, name, scalar);
            check(ctx.getProperty(row, name).asNumber() == 42, "UTF-16 overwrite");
        }
    // Exactly 128 encoded bytes in each case. Appending one unit still
    // fits the UTF-16 input bound, but must miss the shorter property.
    for (const auto &name :
         {std::u16string(64, u'é'), std::u16string(42, u'列') + u"ab", std::u16string(124, u'x') + u"🙂",
          std::u16string(125, u'y') + char16_t(0xdc00)}) {
        auto row = ctx.makeObject();
        auto exact = ctx.makeString(name);
        auto more = ctx.makeString(name + u"z");
        ctx.setProperty(row, name, scalar);
        check(ctx.getPropertyByKey(row, exact).asNumber() == 42, "encoded field at capacity");
        check(ctx.getProperty(row, name + u"z").kind() == Handle::Kind::Undefined &&
                  ctx.getPropertyByKey(row, more).kind() == Handle::Kind::Undefined,
              "truncated property read");
        ctx.setPropertyByKey(row, exact, ctx.makeNumber(8));
        ctx.setProperty(row, name + u"z", scalar);
        check(ctx.getProperty(row, name).asNumber() == 8 &&
                  ctx.getPropertyByKey(row, more).asNumber() == 42,
              "truncated property write");
    }
    ctx.run(R"JS(
        const forwarded=new Proxy({"列🙂":7,"café":11,"\ud800":33},
                                  {get(t,k){return t[k]},set(t,k,v){t[k]=v;return true}});
        for(const key of ["列🙂","café","\ud800"]){
            const old=forwarded[key];
            forwarded[key]=old+2;
            if(forwarded[key]!==old+2)throw new Error("forwarded Unicode key");
        }
        if(forwarded["列🙂"]!==9||forwarded["café"]!==13||forwarded["\ud800"]!==35)
            throw new Error("forwarded Unicode properties");
    )JS");
    Context other(std::cout, options);
    auto foreign = other.makeObject();
    auto target = ctx.makeObject();
    expect<rockjs::Error>([&] { ctx.setProperty(target, u"column", foreign); }, "foreign transition");
    check(ctx.ownPropertyKeys(target).empty(), "foreign transition side effect");
}

void hostWritesAndRoots(rockjs::RunOptions options) {
    Context ctx(std::cout, options);
    for (int n = 0; n < 24; ++n) {
        const auto value = std::string(n, 'z') + "文💡";
        check(ctx.toUtf8(ctx.parseJson("\"" + value + "\"")) == value, "UTF-8 at block boundary");
    }
    auto type = ctx.registerHostObjectType();
    std::weak_ptr<int> weak;
    {
        auto token = std::make_shared<int>(41);
        weak = token;
        auto object = ctx.makeHostObject(type, token);
        token.reset();
        ctx.collectGarbage();
        check(!weak.expired() && ctx.hostObjectData(type, object), "lost held host object");
    }
    ctx.collectGarbage();
    check(weak.expired(), "idle root retained host data");

    auto row = ctx.evaluateScript("const row={id:1, name:'abc'}; row");
    auto alias = row;
    auto id = ctx.makeString(u"id");
    auto job = ctx.evaluateScript("()=>row.id++");
    ctx.enqueueJob(job);
    ctx.setProperty(row, u"id", ctx.makeNumber(7));
    check(!ctx.hasPendingJobs() && ctx.getProperty(row, u"id").asNumber() == 8, "write jobs");
    auto otherRealm = ctx.makeRealm();
    auto text = ctx.evaluateScript(otherRealm, "'跨域'+'🙂'.repeat(3)");
    ctx.setProperty(row, u"name", text);
    auto kept = ctx.getProperty(row, u"name");
    auto make = ctx.evaluateScript("()=>[1,2,3]");
    auto array = ctx.call(make, {});
    auto twin = ctx.call(make, {});
    ctx.setPropertyAtIndex(array, 0, row);
    for (int i = 0; i < 120; ++i) {
        ctx.setPropertyByKey(row, id, ctx.makeNumber(i));
        ctx.setProperty(row, u"name", ctx.makeUtf8String("updated " + std::to_string(i)));
        ctx.setPropertyAtIndex(array, 1, ctx.makeObject());
        ctx.setPropertyByKey(array, ctx.makeNumber(2), ctx.makeNumber(i));
        if (i % 8 == 0)
            ctx.collectGarbage();
    }
    check(ctx.getPropertyAtIndex(twin, 0).asNumber() == 1 &&
              ctx.getPropertyAtIndex(array, 2).asNumber() == 119 &&
              ctx.getProperty(ctx.getPropertyAtIndex(array, 0), u"id").asNumber() == 119,
          "literal sharing");
    check(ctx.toUtf8(kept) == "跨域🙂🙂🙂" &&
              ctx.toUtf8(ctx.getProperty(alias, u"name")) == "updated 119",
          "held handles");
    for (int n : {0, 6}) {
        std::vector<Handle> values{ctx.makeNumber(-0.), ctx.makeObject(), ctx.makeString(u"held")};
        for (int i = 0; i < n; ++i)
            values.push_back(ctx.makeNumber(i));
        ctx.setProperty(values[1], u"id", ctx.makeNumber(17));
        auto call = ctx.makeFunction(u"drop", 3, [&](const auto &, std::span<const Handle> args) {
            values.clear();
            for (int i = 0; i < 8; ++i)
                ctx.makeObject();
            ctx.collectGarbage();
            check(std::signbit(args[0].asNumber()) && ctx.toUtf8(args[2]) == "held", "mixed pins");
            return ctx.getProperty(args[1], u"id");
        });
        check(ctx.call(call, values).asNumber() == 17, "mixed arguments");
    }
    auto proxy = ctx.evaluateScript("new Proxy(row,{set(t,k,v){t[k]=v+1;return true}})");
    ctx.setPropertyByKey(proxy, id, ctx.makeNumber(9));
    check(ctx.getProperty(row, u"id").asNumber() == 10, "proxy write");
    auto inherited = ctx.evaluateScript("Object.create({set id(v){this.saved=v+2}})");
    ctx.setProperty(inherited, u"id", ctx.makeNumber(7));
    check(ctx.getProperty(inherited, u"saved").asNumber() == 9, "inherited write");
    auto locked = ctx.evaluateScript("Object.freeze({id:1})");
    auto frozen = ctx.evaluateScript("Object.freeze([1])");
    expect<rockjs::Error>([&] { ctx.setProperty(locked, u"id", row); }, "locked field");
    expect<rockjs::Error>([&] { ctx.setPropertyByKey(locked, id, row); }, "locked key");
    expect<rockjs::Error>([&] { ctx.setPropertyAtIndex(frozen, 0, row); }, "locked element");
    Context other(std::cout, options);
    auto foreign = other.makeString(u"id");
    expect<rockjs::Error>([&] { ctx.setProperty(row, u"id", foreign); }, "foreign input");
    expect<rockjs::Error>([&] { ctx.setPropertyByKey(row, foreign, row); }, "foreign write key");
    expect<rockjs::Error>([&] { ctx.setPropertyAtIndex(array, 0, foreign); }, "foreign element");
}

void refreshRecords(rockjs::RunOptions options) {
    options.memoryLimit = 4 << 20;
    Context ctx(std::cout, options);
    auto refresh = ctx.evaluateScript(R"JS(
        const input = [2500,2551].map(length => JSON.stringify(
            Array.from({length},(_,id)=>({id,label:"row "+(id%6),ok:id%2===0}))));
        let saved;
        function load(index) {
            saved=JSON.parse(input[index]);
            return saved.length+saved[2].id+saved[20].label.length;
        }
        load
    )JS");
    size_t warm = 0;
    for (int pass = 0; pass < 192; ++pass) {
        const bool extra = pass % 3 == 0;
        auto index = ctx.makeNumber(extra);
        check(ctx.call(refresh, {&index, 1}).asNumber() == (extra ? 2558 : 2507), "refresh records");
        if (pass % 16 == 15) {
            ctx.collectGarbage();
            const auto allocated = ctx.memoryUsage().heap.objects.bytes;
            if (!warm)
                warm = allocated;
            check(allocated <= warm + (64 << 10), "fragmented record batches");
        }
    }
}

void retainedRecords(rockjs::RunOptions options) {
    options.memoryLimit = 4 << 20;
    Context ctx(std::cout, options);
    auto rows = ctx.evaluateScript("Array.from({length:10000},(_,id)=>({id,name:'ready'}))");
    ctx.collectGarbage();
    const auto before = ctx.memoryUsage();
    ctx.setMemoryLimit(before.allocatedBytes + (192 << 10));
    for (int i = 0; i < 12000; ++i) {
        auto entry = ctx.makeObject();
        ctx.setProperty(entry, u"id", ctx.makeNumber(i));
        ctx.setProperty(entry, u"name", ctx.makeUtf8String("entry"));
        if (i == 4096)
            ctx.setPropertyAtIndex(rows, 0, entry);
    }
    auto after = ctx.memoryUsage();
    check(after.gcCount > before.gcCount && after.allocatedBytes <= after.memoryLimit,
          "host allocation under reduced limit");
    check(ctx.getProperty(ctx.getPropertyAtIndex(rows, 0), u"id").asNumber() == 4096 &&
              ctx.getProperty(ctx.getPropertyAtIndex(rows, 9999), u"id").asNumber() == 9999,
          "host batch references");
    ctx.collectGarbage();
    ctx.setGCThreshold(1 << 20);
    ctx.setMemoryLimit(ctx.memoryUsage().allocatedBytes + (128 << 10));
    const auto manual = ctx.memoryUsage().gcCount;
    for (int i = 0; i < 1100; ++i)
        ctx.makeObject();
    check(ctx.memoryUsage().gcCount == manual, "fixed threshold after limit change");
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
            dispatchStackBudget(options);
            proxies(options);
            forwardingLoops(options);
            compactInputs(options);
            queueAndSearch(options);
            cyclicReadsAndSorting(options);
            recordIteration(options);
            stringBatches(options);
            repeatedJson(options);
            hostTransitions(options);
            hostWritesAndRoots(options);
            directReads(options);
            records(options);
            storage(options);
            refreshRecords(options);
            retainedRecords(options);
            garbage(options);
            packedArrays(options);
            dataPaths(options);
            options.stackSize = 1 << 20;
            forwardingLoops(options);
            compactInputs(options);
            queueAndSearch(options);
            cyclicReadsAndSorting(options);
            recordIteration(options);
            stringBatches(options);
            repeatedJson(options);
            hostTransitions(options);
            hostWritesAndRoots(options);
            directReads(options);
            packedArrays(options);
            dataPaths(options);
            conversions(options);
            hostLifetime(options);
            argumentLifetimes(options);
            propertyAndStringPaths(options);
            numericSearch(options);
            options.stackSize = 0;
            options.quickJSCompatibility = true;
            propertyAndStringPaths(options);
            numericSearch(options);
            conversions(options);
            proxies(options);
            forwardingLoops(options);
            compactInputs(options);
            queueAndSearch(options);
            cyclicReadsAndSorting(options);
            recordIteration(options);
            stringBatches(options);
            repeatedJson(options);
            hostTransitions(options);
            hostWritesAndRoots(options);
            directReads(options);
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
