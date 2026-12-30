#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <rockjs/engine.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using rockjs::Context;
using Clock = std::chrono::steady_clock;

namespace {
template <class Run> void measure(Context &ctx, std::string_view name, Run run, size_t expected) {
    std::vector<double> samples;
    for (int i = 0; i < 3; ++i)
        if (run() != expected)
            throw std::runtime_error(std::string(name));
    auto before = ctx.memoryUsage();
    for (int i = 0; i < 25; ++i) {
        auto start = Clock::now();
        auto result = run();
        auto end = Clock::now();
        if (result != expected)
            throw std::runtime_error(std::string(name));
        samples.push_back(std::chrono::duration<double, std::micro>(end - start).count());
    }
    auto after = ctx.memoryUsage();
    std::sort(samples.begin(), samples.end());
    ctx.collectGarbage();
    std::cout << name << " p50_us=" << samples[12] << " p95_us=" << samples[23]
              << " collections=" << after.gcCount - before.gcCount
              << " peak=" << after.peakAllocatedBytes << " retained=" << ctx.memoryUsage().allocatedBytes
              << '\n';
}

void script(std::string_view name, std::string_view setup, std::string_view expression,
            size_t expected) {
    rockjs::RunOptions options;
    options.stackSize = 512 << 10;
    options.memoryLimit = 16 << 20;
    Context ctx(std::cout, options);
    ctx.run(setup);
    measure(ctx, name, [&] { return ctx.evaluateScript(expression).asNumber(); }, expected);
}

size_t readFields(Context &ctx, const Context::ValueHandle &rows, size_t count) {
    size_t checksum = 0;
    for (size_t i = 0; i < count; ++i) {
        auto row = ctx.getPropertyAtIndex(rows, i);
        for (const auto &key : ctx.ownPropertyKeys(row, Context::PropertyKeyKind::String, true)) {
            auto value = ctx.getPropertyByKey(row, key);
            checksum += ctx.toUtf8(key).size();
            if (value.kind() == Context::ValueHandle::Kind::Number)
                checksum += static_cast<size_t>(value.asNumber());
            else
                checksum += ctx.toUtf8(value).size();
        }
    }
    return checksum;
}
} // namespace

int main() {
    constexpr auto setup = R"(
        const target = {amount: 7};
        const proxy = new Proxy(target,{get(t,k,r){return Reflect.get(t,k,r)}});
        const direct = new Proxy(target,{get(t,k){return t[k]}});
        const writer = new Proxy(target,{set(t,k,v){t[k]=v;return true}});
        function write(p){for(let i=0;i<20000;i++)p.amount=i;return target.amount}
        function read(p,k){let n=0;for(let i=0;i<20000;i++)n+=p[k];return n}
        function sum(p) { let n=0; for(let i=0;i<20000;i++) n+=p.amount; return n; }
    )";
    script("plain", setup, "sum(target)", 140000);
    script("proxy_reflect", setup, "sum(proxy)", 140000);
    script("proxy_index", setup, "sum(direct)", 140000);
    script("proxy_computed", setup, "read(proxy,'amount')", 140000);
    script("proxy_set", setup, "write(writer)", 19999);
    script("proxy_set_array", R"(
        const a = Array.from({length: 5000},(_, i)=>i);
        const p = new Proxy(a,{set(t,k,v,r){t[k]=v;return true}});
        function fill(){for(let i=0;i<5000;i++) p[i]=i+1;return a[0]+a[4999]}
    )",
           "fill()", 5001);
    script("array_update", R"(
        const rows=Array.from({length:10000},(_,i)=>i);
        function update(){
            for(let i=100;i<9900;i++) rows[i]=i%100+1;
            return rows[99]+rows[100]+rows[9899]+rows[9900];
        }
    )",
           "update()", 10100);
    script("proxy_array", R"(
        const a = new Proxy(Array.from({length:5000},(_,i)=>i),{get(t,k,r){return Reflect.get(t,k,r)}});
        function sum(){let n=0;for(let i=0;i<5000;i++) n+=a[i];return n}
    )",
           "sum()", 12497500);
    script("strings", R"(
        let previous;
        function rebuild(){
            const rows=[];
            for(let i=0;i<1800;i++) rows.push({id:i,name:"item "+i,x:i+"px",y:(i+1)+"px",
                label:"rate="+(i*12.8).toFixed(1)+" MB/s", text:"row "+i+" of 1800"});
            previous=rows;
            return previous[1799].id;
        }
    )",
           "rebuild()", 1799);
    constexpr auto json = R"(
        const rows = Array.from({length:2500},(_,i)=>({
            id:i, displayName:"Item "+i, status:i%2?"active":"paused", department:"开发",
            priority:i%8, enabled:!!(i%2), tags:["red","blue"]}));
        const encoded=JSON.stringify(rows);
        function decode() {
            const copy=JSON.parse(encoded);
            return copy.length+copy[2499].id+copy[1].tags[0].length;
        }
        function encode() { return JSON.stringify(rows).length === encoded.length ? rows.length : 0; }
    )";
    script("json_parse", json, "decode()", 5002);
    script("json_stringify", json, "encode()", 2500);
    constexpr auto labels = R"(
        const codes = Array.from({length:8}, (_,i)=>"item-00"+i+"-A");
        const title = "ready: \"checked\"\n" + "status ".repeat(10);
        const rows = Array.from({length:2500}, (_,i)=>({id:i,code:codes[i%8],title}));
        const text = JSON.stringify(rows);
        let copy, encoded;
        function read() {
            copy = JSON.parse(text);
            return copy[2499].code === codes[3] && copy[0].title === title ? copy.length : 0;
        }
        function write() {
            encoded = JSON.stringify(rows);
            return encoded.length === text.length ? rows.length : 0;
        }
    )";
    script("json_labels", labels, "read()", 2500);
    script("json_quotes", labels, "write()", 2500);
    script("json_distinct", R"(
        const text=JSON.stringify(Array.from({length:4000},(_,i)=>"user-"+i+"-record"));
        function decode(){const a=JSON.parse(text);return a[1234]==="user-1234-record"?a.length:0}
    )",
           "decode()", 4000);
    constexpr auto data = R"(
        const a=Array.from({length:10000},(_,i)=>i);
        const b=a.slice(0,5000);
        const record={id:1, amount:3, units:4, name:"bill"};
        const keys=["amount","id","units","name"];
        function lookup() {
            let n=0;
            for(let i=0;i<20000;i++) n+=record[keys[i%3]];
            return n;
        }
        function transform() {
            return a.filter(x=>x%2).map(x=>x*2).reduce((n,x)=>n+x,0);
        }
        function combine() {
            const joined=b.concat(a,b);
            return joined.length+joined[14999];
        }
        function search() {
            let n=0;
            for(let i=0;i<100;i++) n+=a.indexOf(9999-i);
            return n;
        }
    )";
    script("computed_fields", data, "lookup()", 53332);
    script("array_gather", R"(
        const a=Array.from({length:10000},(_,i)=>i);
        const order=Array.from({length:10000},(_,i)=>i*773%10000);
        function gather(){let n=0;for(let i=0;i<10000;i++) n+=a[order[i]];return n}
    )",
           "gather()", 49995000);
    script("sort_wide", R"(
        const a=Array.from({length:5000},(_,i)=>(i*773%5000)*1.25);
        function sort(){const b=a.slice().sort((x,y)=>x-y);return b[4000]}
    )",
           "sort()", 5000);
    script("sort_signed", R"(
        const a=Array.from({length:5000},(_,i)=>i*773%500-250);
        function sort(){const b=a.slice().sort((x,y)=>y-x);return b[0]-b[4999]}
    )",
           "sort()", 499);
    script("array_transform", data, "transform()", 50000000);
    script("array_concat", data, "combine()", 29999);
    script("array_search", data, "search()", 994950);
    script("array_edit", R"(
        const original=Array.from({length:10000},(_,i)=>i);
        function edit() {
            const a=original.slice();
            a.unshift(-1,-2);
            const first=a.shift();
            const removed=a.splice(11,4,3,4,5);
            a.copyWithin(2000,1000,7000);
            a.reverse();
            return first+a.length+removed[3]+a[0]+a[7999];
        }
    )",
           "edit()", 21011);
    script("array_copy", R"(
        const original=Array.from({length:10000},(_,i)=>i);
        function copy() {
            const a=original.toReversed().with(-1,8).toSpliced(100,2,10,20,30);
            return a.length+a[0]+a[102]+a[10000]+original[9999];
        }
    )",
           "copy()", 30037);
    script("array_trim", R"(
        let cache;
        function trim() {
            cache=new Array(65536).fill(9);
            cache.length=8;
            return cache.length+cache[7];
        }
    )",
           "trim()", 17);
    script("record_transform", R"(
        const rows=Array.from({length:10000},(_,i)=>({id:i, active:!!(i%2),value:i*2}));
        function select() {
            return rows.filter(r=>r.active).map(r=>r.value).reduce((a,b)=>a+b,0);
        }
    )",
           "select()", 50000000);
    script("record_reduce", R"(
        const rows=Array.from({length:10000},(_,i)=>({id:i,score:i*2}));
        function total() {return rows.reduce((a,r)=>a+r.score,0)}
    )",
           "total()", 99990000);
    script("array_predicates", R"(
        const items=Array.from({length:10000},(_,i)=>i);
        function count() {
            return items.findIndex(x=>x===9999)+items.findLastIndex(x=>x===0)+
                items.some(x=>x>10000)+items.every(x=>x>=0);
        }
    )",
           "count()", 10000);
    script("array_sort", R"(
        const items=Array.from({length:10000},(_,i)=>(i*137)%10000);
        function sort() {const out=items.toSorted((a,b)=>a-b);return out[42]+out[9999]}
    )",
           "sort()", 10041);
    script("computed_writes", R"(
        const rows=Array.from({length:5000},(_,i)=>({id:i,amount:0,unit:2}));
        const keys=["id","amount","unit"];
        function adjust() {
            let sum=0;
            for (const row of rows) {
                row[keys[1]]=row[keys[0]]+row[keys[2]];
                sum+=row[keys[1]];
            }
            return sum;
        }
    )",
           "adjust()", 12507500);
    constexpr auto invoice = R"(
        const rows=Array.from({length:5000},(_,i)=>({id:i,price:3,amount:0}));
        function total(){let n=0;for(const row of rows)n+=row.id*row.price;return n}
        function compute(){
            let n=0;
            for(const row of rows) {row.amount=row.price*row.id;n+=row.amount}
            return n+rows[4999].amount;
        }
    )";
    script("record_products", invoice, "total()", 37492500);
    script("record_update", invoice, "compute()", 37507497);
    constexpr auto proxied = R"(
        const handler={get(t,k){return t[k]},set(t,k,v){t[k]=v;return true}};
        const rows=Array.from({length:5000},(_,id)=>new Proxy({id,unit:2,amount:0},handler));
        function read(){let n=0;for(const r of rows)n+=r.id*r.unit;return n}
        function write(){
            let n=0;
            for(const r of rows){r.amount=r.id+r.unit;n+=r.amount}
            return n+rows[4999].amount;
        }
    )";
    script("proxy_products", proxied, "read()", 24995000);
    script("proxy_update", proxied, "write()", 12512501);
    script("repeated_labels", R"(
        let saved;
        function make(){
            const out=[];
            for(let i=0;i<8192;i++) out.push("product-"+(i%1200)+"-available");
            saved=out;
            return saved[8191]==="product-991-available"?saved.length:0;
        }
    )",
           "make()", 8192);
    script("unicode_labels", R"(
        let saved;
        function make(){
            const out=[];
            for(let i=0;i<2000;i++) out.push("第"+i+"行 📝");
            saved=out;
            return saved[1999]==="第1999行 📝"?saved.length:0;
        }
    )",
           "make()", 2000);
    script("json_descriptions", R"(
        const messages=Array.from({length:6},(_,i)=>"区域"+i+" / "+"最新的配送状态".repeat(25));
        const input=JSON.stringify(Array.from({length:1500},(_,i)=>({id:i,details:messages[i%6]})));
        let saved;
        function read(){
            saved=JSON.parse(input);
            return saved[1499].details===messages[5] ? saved.length+saved[250].id : 0;
        }
    )",
           "read()", 1750);
    script("json_long_distinct", R"(
        const input=JSON.stringify(Array.from({length:1200},(_,i)=>"item"+i+" text".repeat(32)));
        function read(){
            const rows=JSON.parse(input);
            return rows.length+(rows[1199].startsWith("item1199 ")?1:0);
        }
    )",
           "read()", 1201);
    script("json_mixed_numbers", R"(
        const items=Array.from({length:8192},(_,i)=>i%23?i*10003-300000:i/4);
        const text=JSON.stringify(items);
        function encode(){return JSON.stringify(items)===text?items.length:0}
    )",
           "encode()", 8192);
    script("labels", R"(
        let tags;
        function refresh() {
            tags=[];
            for(let i=0;i<1024;++i) tags.push("item-"+i+"px");
            return tags[0].length+tags[1023].length;
        }
    )",
           "refresh()", 19);
    script("array_pop", R"(
        let items;
        function drain() {
            items=new Array(32768).fill(3);
            while(items.length>8) items.pop();
            return items.length+items[7];
        }
    )",
           "drain()", 11);
    constexpr auto queue = R"(
        const source=Array.from({length:4096},(_,i)=>i);
        function consume(){
            const q=source.slice();
            let n=0;
            while(q.length) n+=q.shift();
            return n;
        }
        function rotate(){
            const q=source.slice();
            for(let i=0;i<4096;++i) q.push(q.shift());
            return q.length+q[0]+q[4095];
        }
        function prefix(){
            const q=source.slice();
            let n=0;
            while(q.length) n+=q.splice(0,8)[0];
            return n;
        }
        function trim(k){
            const q=source.slice();
            while(q.length>k) q.shift();
            return q.length+q[0];
        }
    )";
    script("queue_consume", queue, "consume()", 8386560);
    script("queue_rotate", queue, "rotate()", 8191);
    script("queue_prefix", queue, "prefix()", 1046528);
    script("queue_trim", queue, "trim(32)", 4096);
    script("text_search", R"(
        const labels=Array.from({length:4096},(_,i)=>i%2 ? "label" : "长文字");
        function search(){
            let n=0;
            for(let i=0;i<16;i++) n+=labels.indexOf("other")+labels.lastIndexOf("missing");
            return n+32;
        }
    )",
           "search()", 0);
    script("concat_retained", R"(
        const rows=Array.from({length:8192},(_,i)=>i);
        let combined;
        function combine(){
            combined=rows.concat([17,18]);
            return combined.length+combined[8192];
        }
    )",
           "combine()", 8211);
    script("json_escaped", R"(
        const rows=Array.from({length:1000},(_,i)=>({
            id:i,text:"çafé \n\t\"user\" \u0000", suffix:"中文 🙂",skip:i%2?undefined:true}));
        const expected=JSON.stringify(rows);
        function encode(){return JSON.stringify(rows)===expected?rows.length:0}
    )",
           "encode()", 1000);
    script("json_numbers", R"(
        const numbers=Array.from({length:10000},(_,i)=>i);
        let encoded;
        function encode(){encoded=JSON.stringify(numbers);return encoded.length}
    )",
           "encode()", 48891);
    script("proxy_rows", R"(
        const handler={get(t,k){return t[k]},set(t,k,v){t[k]=v;return true}};
        const rows=Array.from({length:3000},(_,i)=>new Proxy({a:i,b:i+1},handler));
        function update(){
            let total=0;
            for(let i=0;i<rows.length;i++){
                const key=i%2?"a":"b", row=rows[i];
                row[key]=i;
                total+=row[key];
            }
            return total;
        }
    )",
           "update()", 4498500);
    script("identity_search", R"(
        const rows=Array.from({length:10000},(_,i)=>({i})), missing={};
        function lookup(){
            let n=0;
            for(let i=0;i<50;i++) n+=rows.indexOf(rows[9999-i])+rows.lastIndexOf(missing);
            return n;
        }
    )",
           "lookup()", 498675);
    script("filter_retained", R"(
        const rows=Array.from({length:10000},(_,i)=>i);
        let kept;
        function select(){kept=rows.filter(x=>x<6000); return kept.length+kept[5999]}
    )",
           "select()", 11999);
    script("json_latin", R"(
        const input=JSON.stringify(Array.from({length:2500},(_,i)=>({id:i,label:i%2?"Café":"Été"})));
        let result;
        function read(){result=JSON.parse(input);return result.length+result[2499].label.charCodeAt(3)}
    )",
           "read()", 2733);
    script("json_ascii", R"(
        const input=JSON.stringify(Array.from({length:2500},(_,i)=>({id:i,label:"status",ok:true})));
        let result;
        function read(){result=JSON.parse(input);return result.length+result[2499].id}
    )",
           "read()", 4999);
    script("typed_copy", R"(
        const numbers=new Uint32Array(65536), view=new Float64Array(numbers.length);
        numbers[65535]=1234;
        function copy() {
            numbers[0]++; numbers[65535]=1234;
            view.set(numbers);
            return view[65535]+view[0]-numbers[0];
        }
    )",
           "copy()", 1234);
    script("typed_overlap", R"(
        const store=new ArrayBuffer(8*32768);
        const input=new Uint16Array(store,0,32768);
        const dest=new Float32Array(store,4,32768);
        function move() {input.fill(257);dest.set(input);return dest[0]+dest[32767]}
    )",
           "move()", 514);
    script("text_join", R"(
        const words=Array.from({length:10000},(_,i)=>i%2?"alpha":"bravo");
        function join(){return words.join("|").length}
    )",
           "join()", 59999);
    rockjs::RunOptions options;
    options.memoryLimit = 16 << 20;
    {
        Context host(std::cout, options);
        auto text = host.evaluateScript("'编译é💡'.repeat(8192)");
        measure(host, "host_repeat", [&] { return host.toUtf8(text).size(); }, 98304);
    }
    {
        Context host(std::cout, options);
        auto values =
            host.evaluateScript("Array.from({length:100000},(_,i)=>[null,false,true,undefined,i][i%5])");
        measure(
            host, "collect_mixed",
            [&] {
                host.collectGarbage();
                return host.getProperty(values, u"length").asNumber();
            },
            100000);
    }
    {
        Context host(std::cout, options);
        std::u16string text(96, u'ÿ');
        std::string bytes(96, 'a');
        measure(
            host, "host_strings",
            [&] {
                size_t length = 0;
                for (int i = 0; i < 1000; ++i) {
                    text.back() = char16_t(i % 256);
                    bytes.back() = char('a' + i % 26);
                    auto a = host.makeString(text), b = host.makeUtf8String(bytes);
                    length += host.getProperty(a, u"length").asNumber() +
                              host.getProperty(b, u"length").asNumber();
                }
                return length;
            },
            192000);
    }
    {
        Context host(std::cout, options);
        auto values = host.evaluateScript("Array.from({length:100000},(_,i)=>i+0.5)");
        measure(
            host, "collect_numbers",
            [&] {
                host.collectGarbage();
                return host.getProperty(values, u"length").asNumber();
            },
            100000);
    }
    {
        Context host(std::cout, options);
        std::string input = "[";
        for (int i = 0; i < 12500; ++i)
            input += std::to_string(i) + (i == 12499 ? "]" : ",");
        auto values = host.parseJson(input);
        measure(
            host, "host_json",
            [&] {
                values = host.parseJson(input);
                return host.getPropertyAtIndex(values, 12499).asNumber();
            },
            12499);
    }
    {
        Context host(std::cout, options);
        auto values = host.evaluateScript(R"(
            Array.from({length:5000},(_,i)=>({id:i,status:i%2?"ready":"pause",active:true}))
        )");
        measure(
            host, "records_labels",
            [&] {
                size_t size = 0;
                bool accepted =
                    host.visitDataRecords(values, [&](std::span<Context::RecordField> fields) {
                        size += std::get<std::string>(fields[1].value).size();
                    });
                return accepted ? size : 0;
            },
            25000);
    }
    {
        Context host(std::cout, options);
        measure(
            host, "host_churn",
            [&] {
                size_t sum = 0;
                for (int i = 0; i < 2000; ++i) {
                    auto row = host.makeObject();
                    host.setProperty(row, u"id", host.makeNumber(i));
                    host.setProperty(
                        row, u"name",
                        host.makeUtf8String("Transient record from an embedding application"));
                    sum += static_cast<size_t>(host.getProperty(row, u"id").asNumber());
                }
                return sum;
            },
            1999000);
    }
    {
        Context host(std::cout, options);
        auto record = host.evaluateScript("({id:1, count:0})");
        auto list = host.evaluateScript("[0,1,2,3]");
        auto count = host.makeUtf8String("count");
        measure(
            host, "host_update",
            [&] {
                for (int i = 0; i < 2000; ++i) {
                    auto n = host.makeNumber(i);
                    host.setProperty(record, u"id", n);
                    host.setPropertyByKey(record, count, n);
                    host.setPropertyAtIndex(list, i % 4, n);
                }
                return host.getProperty(record, u"id").asNumber() +
                       host.getPropertyByKey(record, count).asNumber() +
                       host.getPropertyAtIndex(list, 3).asNumber();
            },
            5997);
    }
    {
        Context host(std::cout, options);
        auto add = host.evaluateScript("(a,b)=>a+b");
        measure(
            host, "host_call",
            [&] {
                size_t total = 0;
                for (int i = 0; i < 3000; ++i) {
                    const Context::ValueHandle args[] = {host.makeNumber(i), host.makeNumber(2)};
                    total += static_cast<size_t>(host.call(add, args).asNumber());
                }
                return total;
            },
            4504500);
        auto native = host.makeFunction(u"add", 2, [&](const auto &, auto args) {
            return host.makeNumber(args[0].asNumber() + args[1].asNumber());
        });
        host.setProperty(host.globalObject(), u"add", native);
        host.run("function work(){let total=0;for(let i=0;i<3000;i++)total+=add(i,2);return total}");
        measure(
            host, "native_callback", [&] { return host.evaluateScript("work()").asNumber(); }, 4504500);
    }
    script("number_strings", R"(
        function convert() {
            let count=0;
            for(let i=0; i<1024; ++i) count += String(i).length;
            return count;
        }
    )",
           "convert()", 2986);
    constexpr auto input =
        R"(Array.from({length:5000},(_,i)=>({id:i,tag:'entry',value:3,label:'中文'})))";
    constexpr size_t total = 4999 * 5000 / 2 + 5000 * (2 + 3 + 5 + 5 + 5 + 3 + 6);
    {
        Context ctx(std::cout, options);
        auto rows = ctx.evaluateScript(input);
        measure(ctx, "fields", [&] { return readFields(ctx, rows, 5000); }, total);
    }
    {
        std::atomic<bool> interrupted = false;
        auto watched = options;
        watched.interruptFlag = &interrupted;
        watched.drainJobs = false;
        Context host(std::cout, watched);
        auto rows = host.evaluateScript(input);
        measure(host, "watched_fields", [&] { return readFields(host, rows, 5000); }, total);
    }
    Context ctx(std::cout, options);
    auto rows = ctx.evaluateScript(input);
    measure(
        ctx, "collect",
        [&] {
            ctx.collectGarbage();
            return ctx.getProperty(rows, u"length").asNumber();
        },
        5000);
    measure(
        ctx, "records",
        [&] {
            size_t checksum = 0;
            bool accepted = ctx.visitDataRecords(rows, [&](std::span<Context::RecordField> fields) {
                for (auto &field : fields) {
                    checksum += field.name.size();
                    if (auto *number = std::get_if<double>(&field.value))
                        checksum += static_cast<size_t>(*number);
                    else
                        checksum += std::get<std::string>(field.value).size();
                }
            });
            return accepted ? checksum : 0;
        },
        total);
}
