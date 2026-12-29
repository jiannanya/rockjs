"""Independent applications for training the macOS linker layout."""


COMMON_SCRIPTS = {
    "record-updates": """
        var cursor = 11;
        function takeNext() { cursor = (cursor * 65 + 41) & 4095; return cursor; }
        function addRecords(target, records) {
            for (let i = 0; i < records.length; ++i) target.total += records[i].amount;
        }
        const ledger = {total: 0};
        const records = Array.from({length: 32}, () => ({amount: takeNext(), tag: "report"}));
        for (let repeat = 0; repeat < 24; ++repeat) addRecords(ledger, records);
        print(JSON.stringify(ledger));
    """,
    "filtered-readings": """
        const series = Array.from({length: 128}, (_, i) => i / 4 + (i & 3));
        const centers = new Float64Array(series.length - 2);
        function smooth(data, out) {
            for (let i = 1; i < data.length - 1; ++i)
                out[i - 1] = data[i] * 0.5 + (data[i - 1] + data[i + 1]) * 0.25;
        }
        for (let trial = 0; trial < 16; ++trial) smooth(series, centers);
        print(JSON.stringify([centers[0], centers.at(-1), centers.length]));
    """,
    "parsed-fields": """
        const input = JSON.parse('{"departments":[{"name":"A1","count":7},{"name":"C4","count":5}]}');
        const limit = input.departments.reduce((total, record) => total + record.count, 0);
        print(limit, input.departments.map(record => record.name).join(','));
    """,
    "text-pipeline": r"""
        const rows = ["  team:1 ", " team:2 ", "  ops:7  "];
        const groups = [];
        for (const row of rows) {
            const entry = /^(\w+):(\d+)$/.exec(row.trim());
            if (entry) groups.push(entry[1] + "-" + entry[2].padStart(3, '0'));
        }
        print(groups.join(' '));
    """,
    "bigint-record": """
        const value = (1n << 191n) | 0x701n;
        const rotated = BigInt.asUintN(192, value << 7n | value >> 185n);
        print(rotated.toString(16));
    """,
    "function-instances": """
        function factory(offset) {
            return { read(value = 7) { return value + offset; }};
        }
        const selected = factory(2);
        print([selected.read(), selected.read(100)].join(':'));
    """,
    'inventory': """
    const qty=[], prices=[], cost=[];
    for(let day=0;day<360;day++){qty.push((day*5+7)%29); prices.push(0.04+day*0.02); cost.push(0);}
    function close(q,p,c) {
        let total=0;
        for(let i=0;i<q.length;++i){const v=q[i]*p[i]; c[i]=v; total+=v;}
        return total;
    }
    let value;
    for(let report=0;report<65;++report) value=close(qty,prices,cost);
    print(JSON.stringify({value,first:cost[0],last:cost.at(-1)}));
    """,
    'daily-average': """
    function summarize(x, width) {
        let count=0, mean=0;
        for(let i=0;i<x.length;i++){let reading=x[i]; if(reading>width){++count;mean+=(reading-mean)/count;}}
        return mean;
    }
    let data=[]; for(let i=0;i<768;i++) data.push(i*i%37);
    let result=[]; for(let i=0;i<36;++i) result.push(summarize(data,i));
    print(JSON.stringify(result));
    """,
    'ledger': """
    function forecast(value, pct, period) {
        for (let i=1;i<=period;i++) value=value+value*pct;
        return value;
    }
    let closing=0;
    for (let i=0;i<30;i++) closing+=forecast(i+120,0.0021,360);
    print(closing);
    """,
    'histogram': """
    let readings = new Uint16Array(700), peaks=new Int32Array(16);
    for(let i=0;i<readings.length;++i) readings[i]=i*51;
    function count(readings, peaks) {
        for(let n=0;n<readings.length;n++)++peaks[readings[n]>>>12];
    }
    for (let i=0;i<40;++i) count(readings,peaks);
    print(JSON.stringify(Array.from(peaks)));
    """,
    'color-map': """
    function convert(src,dst,n) {
        for(let i=0;i<n;++i) {
            const pixel=src[i];
            dst[i]=((pixel>>3)&31)|((pixel>>6)&992)|((pixel>>9)&31744);
        }
    }
    const source=[], reduced=[];
    for(let i=0;i<341;++i) { source.push((i*99001)&0xffffff); reduced.push(0); }
    for(let pass=0;pass<60;pass++)convert(source,reduced,source.length);
    print(JSON.stringify([reduced[100],reduced.at(-2)]));
    """,
    'method-chain': """
    class Record {
        constructor(step){ this.last=0;this.step=step;this.closed=false; }
        next() { if(this.closed) return 0; this.last+=this.step; return this.last; }
        finish() { this.closed=true; return this.last; }
    }
    let queue=Array.from({length:25},(_,i)=>new Record(i*2+1));
    for(let i=0;i<200;++i) for(const entry of queue) entry.next();
    print(queue.map(r=>r.finish()).join(' '));
    """,
}


# User-defined rules, table views and edit-time validation exercise the
# path between the running VM and the compiler in short-lived processes.
RUNTIME_PROGRAMS = {
    "digest": """
        function select(expression, row) { return eval(expression); }
        const data = {limit:100, tax:3, count:7};
        let sum = 0;
        for (let i=1; i<=135; ++i)
            sum += select('row.count*' + i + ' + row.tax', data);
        print(sum);
    """,
    "rows": """
        const formatters = [];
        for (let i=0; i<30; ++i) {
            const body = 'const col = row[' + (i%3) + '];return col + " USD";';
            formatters.push(Function("row", body));
        }
        const out = formatters.map(f=>f([9,2,5]));
        print(JSON.stringify(out));
    """,
    "editor": """
        var settings = {tax:2}, log = [];
        function read(setting) { return eval('settings.' + setting); }
        for (let token of ["tax", "subtotal", "total"]) {
            const formatter = new Function('price', 'return "' + token + '=" + (price || 0)');
            log.push(formatter(read(token)));
        }
        print(log.join("|"));
    """,
    "loader": """
        let table = {};
        for(let n=0; n<55; n++) {
            const spec = 'function rule' + n + '(a){return a*' + n + '}; rule' + n;
            table['r'+n] = (0,eval)(spec);
        }
        print(table.r7(6));
    """,
    "transform": """
        function compile(fields) {
            const definitions = fields.map(f => 'record.' + f + ' || ""').join(', ');
            return new Function("record", "return [" + definitions + "];");
        }
        let out = [], data = {price:4, name:"supplies"};
        for(let j=0;j<65;++j) {
            let cols = compile(["name", "tax"+j, "price"]);
            out.push(cols(data).join(" "));
        }
        print(JSON.stringify(out));
    """,
    "validator": """
        let accepted = [];
        for(let i=0;i<90;i++) {
            let value = i * i;
            let label = eval("'value:' + value");
            let fn = Function('x', 'return x % ' + (i+1) + ' < 1');
            if (fn(value)) accepted.push(label);
        }
        print(accepted.length);
    """,
}


# Keep short binary data workflows separate so their weight stays fixed as
# new array types and encodings are added.
BUFFER_PROGRAMS = {
    "sound": """
        function level(samples) {
            const magnitudes = samples.map(Math.abs);
            const ordered = magnitudes.toSorted();
            const clip = Math.floor(ordered.length * .95);
            return [ordered[clip], ordered.at(-1)];
        }
        let data = new Float32Array(1800);
        for (let i = 0; i < data.length; ++i)
            data[i] = Math.sin(i * 0.045) * (1 - i / data.length);
        const [peak, max] = level(data);
        if (peak > max || peak < .1) throw Error("level");
        print(peak, max);
    """,
    "packets": """
        const bytes = Uint8Array.fromHex("21000490c500001ac0ff004a");
        const view = new DataView(bytes.buffer);
        let totals = new Uint16Array(256);
        for (let i = 0; i < bytes.length; i += 4) {
            const channel = view.getUint8(i);
            totals[channel] += view.getUint16(i + 2, false);
        }
        totals.sort();
        if (totals.at(-1) !== 1168) throw Error("packets");
        print(totals.slice(-3).join(","));
    """,
    "timestamps": """
        let base = 1735000053346000000n;
        let times = new BigUint64Array(400);
        for (let i=0; i<times.length; ++i)
            times[i] = base + BigInt(i % 13) * 250000n;
        times.sort();
        let slots = [];
        for (let t of times)
            if (t !== slots.at(-1)) slots.push(t);
        if (slots.length !== 13) throw Error("timestamps");
        print(slots.at(-1) - slots[0]);
    """,
    "palette": """
        const colors = new Uint8ClampedArray(3 * 400);
        for (let pixel=0; pixel<colors.length; pixel+=3) {
            colors[pixel] = pixel % 201;
            colors[pixel+1] = 100 - pixel % 180;
            colors[pixel+2] = 261 - pixel % 31;
        }
        let luma = new Uint8Array(colors.length / 3);
        for (let i=0; i<luma.length; ++i) {
            const at=3*i;
            luma[i] = (2*colors[at]+4*colors[at+1]+colors[at+2])/7;
        }
        let range = luma.toSorted((x,y) => y-x);
        if (range[0] < range.at(-1)) throw Error("range");
        print(range[0],range.at(-1));
    """,
}


def libraries():
    bodies = [
        'function scaleID(values, rate) { var balance=0; for(var n=0;n<values.length;n++){ var x=values[n]; if(x>0)balance+=x*rate;else balance-=rate; } return balance; }',
        'function decodeID(text,defaultValue){ var a = String(text).split(","); if (a.length<3) return defaultValue; try {return [Number(a[1]), Number(a[0]),Number(a[2])];}catch(e){return defaultValue;} }',
        'function lookupID(obj,field) { if (obj==null) return ""; var title=obj.title, entry=obj[field]||title; return String(entry)+"-ID"; }',
        'function fillID(count,value){var dest=new Array(count), i; for (i=0;i<count;i++) dest[i]={x:i,y:value+i,visible:(i%7)!=0}; return dest;}',
        'function histogramID(entries){var map=new Map(); for(const row of entries){ var pair=map.get(row.key); if (!pair) map.set(row.key,[row]);else pair.push(row);} return map;}',
        'function namesID(a, b){var list=a.concat(b);list.sort(function byName(a,b){return a.name<b.name?-1:a.name>b.name?1:0;});return list.map(function(k){return k.name;});}',
        'function crcID(input) {var x=0;for(var i=0;i<input.length;i++) { x=(x*131+input.charCodeAt(i))|0; x^=x>>>17;}return x;}',
        'function rangeID(array,l,r){ let sum=0; for(let i=l; i<r; ++i){if(i in array)sum+=array[i];} return sum; }',
    ]
    library = '"use strict";\n' + '\n'.join(body.replace("ID", str(n)) for n in range(30) for body in bodies)
    code = [
        'print(scale5([2,6,9,3,1,4],0.27));',
        'print(decode10("78,44,20",0).join("/"));',
        'print(lookup23({title:"waiting",message:"done"},"message"));',
        'print(fill22(24,32)[20].x);',
        'print(histogram27([{key:"a"},{key:"b"}]).size);',
        'print(names0([{name:"C"}],[{name:"B"}]).join("-"));',
        'print(crc18("accumulator"));',
        'print(range29([3,,4,5,6],0,5));',
    ]
    return {f"library-{i}": library + "\n" + call for i, call in enumerate(code)}


def streamed_script():
    declarations = [
        f"function readLevel{index}(data = {{value: {index}}}) {{\n"
        "  let total = 0;\n"
        "  for (let offset = 0; offset < 4; ++offset) total += data.value + offset;\n"
        "  return total;\n"
        "}\n"
        for index in range(180)
    ]
    return ('"use strict";\n' + "".join(declarations) +
                            "print(readLevel0() + readLevel179());\n")


def services():
    text = '''
function adjustID(values,p) {var total=0; for (var i=0;i<values.length;++i)total+=values[i]*p;return total;}
function joinID(product) {return product.kind+": "+product.count;}
function findID(items,target){var i=0;while(i<items.length && items[i]!==target)++i;return i;}
function roundID(q,n){var v=10**n;return Math.round(q/v)*v;}
function encodeID(key){var a="";for(var i=0;i<8;i++)a+=String.fromCharCode(72+((key>>i)&7));return a;}
function detachID(state){return BigInt.asUintN(33, (state<<1n)+134n);}
function padID(name,w) {while(name.length<w)name+='.';return name;}
function partitionID(items,x){var head=[],tail=[];for(var i of items) (i>x ? tail : head).push(i);return [head,tail];}
function expireID(ttl){return new Date(1483228800000+ttl*1000).toISOString();}
function matchesID(name){return /^[A-Za-z]+_\\d+$/.test(name);}
'''
    jobs = (
        'print(adjust41([1,2,3],3));',
        'print(join7({kind:"test",count:12}));',
        'print(find2(["a","b","c"],"b"));',
        'print(round14(1245,3));',
        'print(encode32(54));',
        'print(detach41(123456789n));',
        'print(pad9("name",18));',
        'print(partition41([1,5,7],2));',
        'print(expire5(64));',
        'print(matches25("acme_45"));',
    )
    helpers = "\n".join(text.replace("ID", str(index)) for index in range(42))
    return {f"service-{index}": helpers + "\n" + job + "\n" for index, job in enumerate(jobs)}


def applications(temporary):
    """Each category has its own weight regardless of the number of runs."""
    yield "startup", ["-e", ""]
    yield "startup", ["-e", 'print("hello",40+2)']
    scripts = {**COMMON_SCRIPTS, **libraries(), "streamed-script": streamed_script()}
    for name, text in sorted(scripts.items()):
        path = temporary / f"{name}.js"
        path.write_text(text, encoding="ascii")
        large = len(text) >= 16384
        yield "library" if large else "sample", [path]
        if not large or name in ("library-0", "streamed-script"):
            yield "check-large" if large else "check", ["--check", path]
    for name, text in services().items():
        path = temporary / f"{name}.js"
        path.write_text(text, encoding="ascii")
        yield "service", [path]
        if name == "service-0":
            yield "check-large", ["--check", path]
    for family, programs in (("runtime", RUNTIME_PROGRAMS), ("buffers", BUFFER_PROGRAMS)):
        for name, text in programs.items():
            path = temporary / f"{family}-{name}.js"
            path.write_text(text, encoding="ascii")
            yield family, [path]
