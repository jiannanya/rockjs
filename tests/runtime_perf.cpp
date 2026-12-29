#include <algorithm>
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
    rockjs::RunOptions options;
    options.memoryLimit = 16 << 20;
    constexpr auto input =
        R"(Array.from({length:5000},(_,i)=>({id:i,tag:'entry',value:3,label:'中文'})))";
    constexpr size_t total = 4999 * 5000 / 2 + 5000 * (2 + 3 + 5 + 5 + 5 + 3 + 6);
    {
        Context ctx(std::cout, options);
        auto rows = ctx.evaluateScript(input);
        measure(ctx, "fields", [&] { return readFields(ctx, rows, 5000); }, total);
    }
    Context ctx(std::cout, options);
    auto rows = ctx.evaluateScript(input);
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
