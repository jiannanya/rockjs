# rockjs

rockjs 是一个用 C++20 编写的 JavaScript 字节码解释器，提供命令行程序和可嵌入的静态库。词法分析、解析、字节码、解释循环、垃圾回收、BigInt 和正则表达式引擎均由本项目实现。构建使用 CMake 和 Ninja，目前只依赖 C++ 标准库。

## 构建和使用

需要支持 C++20 的编译器、CMake 3.25 或更新版本以及 Ninja。

```sh
cmake --preset release
cmake --build --preset release
ctest --test-dir build/release --output-on-failure

build/release/rockjs -e 'function add(a,b){return a+b} print(add(20,22))'
build/release/rockjs --backend=stack example.js
build/release/rockjs --backend=register --dispatch-stats example.js
build/release/rockjs --check example.js
build/release/rockjs example.js first second
build/release/rockjs --std example.js
```

独立构建时，`rockjs_runtime_tests` 在栈和寄存器后端检查代理、数组回调与自定义构造器、JSON 转义与重复键、类型数组重叠复制、宿主句柄、内存限额与垃圾回收。类型数组测试分别验证默认模式的快照语义和兼容模式的前向写入顺序。

用 `cmake --build --preset release --target rockjs_runtime_perf` 构建微基准，再运行 `build/release/rockjs_runtime_perf`。每个场景预热 3 次、采样 25 次，输出耗时分位数、采样期间的 GC 次数、该上下文的计费峰值及一次手动回收后的占用。计时前后校验结果，耗时不参与测试通过条件。

比较两个版本时，对两个引擎使用同一份 [runtime_perf.cpp](tests/runtime_perf.cpp)、编译选项和链接方式，交替运行多轮。监测 JSON、数组、字符串、类型数组、代理与宿主访问时分别记录各场景的数据。`host_churn` 连续从 C++ 创建和读写临时记录，全程无需脚本触发自动回收。`peak` 和 `retained` 是引擎计费字节，进程常驻内存需另行测量。

`proxy_set` 和 `proxy_set_array` 测量代理直接转发已有字段和数组下标写入的耗时。`array_edit`、`array_copy` 和 `array_trim` 分别覆盖密集数组的原地编辑、复制与大幅缩短。缩短数组时，引擎会尝试释放闲置容量。自动回收可为每类对象保留一个空闲页，显式调用 `collectGarbage()` 时会释放这些空闲页。

`record_transform`、`record_reduce` 和 `array_predicates` 覆盖普通记录的单字段读取、数值归约和短路查找。只有能确认回调没有可观察副作用时才直接读取字段。遇到访问器、代理或需要调用用户代码的类型转换时，引擎按常规方式执行回调。`records` 测量宿主逐行访问，重复短字符串的 UTF-8 编码结果只在本次访问期间复用，宿主可移动或改写收到的字符串。

`record_products`、`record_update` 和 `computed_writes` 覆盖逐行数值运算、写入及动态列名。`proxy_products` 和 `proxy_update` 使用共享处理器的代理记录。引擎在首次写入前检查整批记录的字段、可写性和代理转发行为。检查失败时，原循环仍从第一行开始，避免重复写入或触发额外的访问器调用。`queue_consume` 和 `queue_rotate` 分别覆盖队首消费和循环轮转。

`repeated_labels` 和 `unicode_labels` 测量短文本拼接与回收。`json_descriptions`、`json_long_distinct` 和 `json_mixed_numbers` 分别测量长文本重复、长文本各不相同，以及多种数值混合的场景。短字符串缓存仅保留弱引用，显式回收会清空缓存。

`-` 从标准输入读取源码。`scriptArgs[0]` 是脚本名，其余项依次对应命令行参数。`--check` 执行解析和字节码生成。CLI 支持导入 `std` 和 `os` 原生模块，`--std` 同时把两个模块的命名空间挂到全局对象上。宿主模块提供缓冲文件和文件描述符读写、格式化输出、文件元数据、符号链接、管道、环境变量、目录操作和定时器。POSIX 平台还支持文件描述符就绪回调。`std.evalScript` 支持顶层 `await`，`std.parseExtJSON` 接受扩展 JSON 格式，`std.exit` 可指定 CLI 的退出状态。语法错误和未捕获异常使进程以非零状态退出。

`--strict` 以严格模式编译入口脚本。`--strip-source` 省去函数源码存储，`Function.prototype.toString()` 返回原生函数形式。`-I FILE` 或 `--include FILE` 可重复指定，在同一全局环境中按顺序执行这些脚本，再加载入口。`-q` 或 `--quit` 初始化引擎后直接退出。

使用 `--quickjs-compat` 或设置 `RunOptions::quickJSCompatibility` 可复现 QuickJS 2026-06-04 的部分可观察行为。该选项允许删除 `String.prototype.length`，使用 QuickJS 的 `Iterator.prototype.constructor` 访问器名称、参数个数和赋值规则，在直接读取弱引用时尝试提前回收无强引用的目标，并复现 QuickJS 对二次幂数值的非十进制舍入规则。修改只作用于该执行环境和它创建的 Realm、Worker。额外实现的内建属性仍然可用。默认设置保留标准属性描述符和同一作业内的弱引用目标。

默认模式下，`Object.defineProperties` 和 `Object.create` 先转换全部属性描述符，转换成功后才开始定义属性。兼容模式先收集可枚举键，再逐个读取并定义属性。后续转换抛错时，先前完成的写入仍然可见。兼容模式还会按 QuickJS 的顺序调用嵌套代理的陷阱、查询对象是否密封或冻结，并在 `for...in` 到达每层原型时收集该层的键。

兼容模式下，`String.prototype.matchAll` 在检查 `Symbol.match` 和 `flags` 之前读取 `Symbol.matchAll`。当 `match`、`matchAll` 或 `search` 读取到的协议方法为 `null` 或 `undefined` 时，内置正则构造器会接收原始参数。默认模式按标准顺序检查并转换参数。

兼容模式会将同一套语法选项传给入口、模块、预加载脚本、动态函数、`eval`、REPL 和 Worker。它允许使用 `eval` 和 `arguments` 作为类名，并按 QuickJS 的规则处理箭头前和单行注释后的换行符。它也会匹配绑定函数的原型选择，以及绑定函数、代理和内建构造函数的源码表示。嵌入端可用 `checkWithOptions` 在语法检查时复用执行选项。

兼容模式按 QuickJS 的顺序调用数组排序比较器。对于 TypedArray，它会保留排序快照中的浮点位模式，在 `set` 复制空视图时跳过 Number 与 BigInt 的类型匹配，并将自定义 `Symbol.species` 结果的元素转换推迟到实际写入时。默认模式会在调用 `map` 的回调之前检查结果视图的元素类型。

兼容模式还会按 QuickJS 的规则计算本地日期。读取时区时，负时间戳向零截断到秒，历史时区偏移向零截断到分钟。构造和解析没有显式时区的本地时间时，使用相同年月日和时分秒对应的 UTC 时刻查询一次偏移。默认模式保留历史偏移的秒数，夏令时重叠时选较早时刻，遇到跳过的时段则按跳变幅度顺延。

兼容模式下，`Date.parse` 和 `new Date(text)` 还接受英文月份、日期前的时间、括号注释、逗号分隔的小数秒等输入。显式时区可能让时间戳超出日期范围。以 `+275760-09-13T00:00:00-01:00` 为例，QuickJS 在应用偏移前检查日期范围，`Date.parse` 返回 `8640000003600000`，而构造器对最终时间戳再次检查，结果是无效日期。rockjs 在兼容模式中保留这一差异。

只需提前回收行为时可以单独使用 `--eager-weak-refs` 或 `RunOptions::eagerWeakRefs`。嵌入端的值句柄始终构成强引用。嵌套原生调用可能在局部变量中保留值，解释器会把这些调用中的回收推迟到安全位置。

默认运行时的 `RegExp` 构造器保持 QuickJS 的自有属性列表。需要旧式静态属性的程序可使用 `rockjs --legacy-regexp-statics` 或嵌入接口 `RunOptions::legacyRegExpStatics`。开启后，`RegExp.input`、`lastMatch`、`lastParen`、左右上下文、别名和 `$1` 至 `$9` 在各自的 Realm 保存上次成功匹配的信息。该模式按需保留输入字符串，可能增加存活内存。

`-i` 或 `--interactive` 进入交互模式。直接从终端运行且省略脚本时也会进入交互模式。会话保留声明和最近结果 `_`，支持多行输入和顶层 `await`。POSIX 终端支持行编辑、会话内历史以及 Tab 补全。`\h` 显示命令，`\q` 退出。

`--memory-limit BYTES` 为命令行进程设置分配预算，例如 `rockjs --memory-limit 16M app.js`。支持字节数、`k`、`K`、`M`、`G`，设为 0 关闭。编译器、运行时、缓冲区和 Worker 共享预算，按仍未释放的请求字节计费。分配器元数据、原生线程栈、映射的代码页和系统库内部开销不计入，实际峰值 RSS 需要另行测量。相同脚本在 rockjs 和 QuickJS 触发限制的阈值可能不同。嵌入库保留宿主的分配器。

`--stack-size BYTES` 为脚本调用配置原生栈限额，支持 `k`、`m`、`g` 单位。`-d` 或 `--dump` 在执行结束时输出堆页、字节码记录及密集元素、字符串和缓冲区的后备存储容量。

`-T` 或 `--trace` 在线记录堆页、独立堆对象、密集元素和普通 ArrayBuffer 后备存储的分配与释放。记录写入脚本的输出流，包含分配字节数和相对地址。嵌入宿主可通过 `RunOptions::traceAllocations` 启用相同的记录。

默认使用寄存器后端。两种后端共享解析器、对象模型和标准库。`--dispatch-stats` 在标准错误上输出主解释循环分派数、进入寄存器指令的次数、守卫失败次数和索引循环内部的指令数。

对于允许重名形参的非严格函数，函数体按最后一个同名形参取值。启用 `--quickjs-compat` 后，形参各有独立的实参映射，直接 `eval` 按声明顺序查找，可能读到第一个同名形参。该选项也会调整 `with` 作用域中赋值引用的查找时机、全局属性的可写性检查、数组长度转换顺序和部分异常的消息及位置。

脚本执行结束后按入队顺序清空 Promise 微任务，未处理的拒绝使 CLI 以非零状态退出。`--no-unhandled-rejection` 可关闭这项报告。支持 `function*`、`yield*`、`async/await`、异步生成器和 `for await...of`。非严格脚本支持 `with` 和 `Symbol.unscopables`，经闭包、直接 `eval` 或生成器恢复时仍按所在对象环境查找名称。CLI 将 `.mjs` 文件和以静态 `import` 或 `export` 开头的文件按模块加载。`--module` 和 `--script` 可显式选择解析方式，`--check=resolve` 验证模块链接。

默认模式的 `for await...of` 在迭代结束时跳过终止项的 `value`，提前退出时等待 `return()` 的结果。启用 `--quickjs-compat` 后，它会读取终止项的 `value`，在正常结束和提前退出时都同步调用可用的 `return()`，不等待其返回的 Promise。两种模式都会优先使用异步迭代器，并在每次读取下一项时让出执行权。

默认模式下，`Iterator.from` 的包装器透明转发迭代结果，`drop` 跳过元素时不读取 `value`。启用 `--quickjs-compat` 后，包装器会检查 `next()` 的结果并忽略终止值，`drop` 也会读取跳过的值。兼容模式还保留 `Iterator.concat` 的原始 `return()` 返回值。没有活动迭代器时，该返回值是 `undefined`。数组、函数调用和构造调用的展开操作会先探测一次 `Symbol.iterator`，再取出并调用迭代器工厂。

默认模式下，`BigInt.asUintN` 按指定宽度计算非负余数。启用 `--quickjs-compat` 后，64 位整数倍的宽度按有符号数解释。宽度超过 64 位且含有不足一个字的高位时，能由低位完整字表示的负数保持原值。

在 `null` 或 `undefined` 上读取计算属性时，求值键表达式后直接抛出 `TypeError`。在兼容模式下，简单赋值和删除会在抛错前将键转为原始值。键转换本身抛出的异常会传播到调用方。

当 JSON 对象含有重名的键时，`JSON.parse` 使用最后一次出现的值。默认模式下，复原函数的 `context.source` 来自最后一次出现的原始文本。启用 `--quickjs-compat` 后，解析器保留第一次出现的记录，仅在值与该记录相符时提供原始文本。

启用 `--quickjs-compat` 后，`Set.prototype.isDisjointFrom` 和 `isSupersetOf` 在遍历对方的键时一旦确定结果为 `false`，仍会关闭迭代器，关闭时抛出的异常不会改变这个结果。对于自定义 Promise 构造函数返回的 thenable，`Promise.allSettled` 分别限制成功和失败回调的调用次数。如果同一个 thenable 调用两种回调，自定义构造函数可以提前看到部分结果。默认模式下，每个输入只有第一次回调生效。

默认文件加载器在静态和动态导入时将小写 `.json` 后缀识别为 JSON。静态和动态导入支持 `json`、`text` 和 `bytes` 类型的导入属性。字节模块保留文件原始字节，默认导出由不可变 ArrayBuffer 支持的 Uint8Array。嵌入式模块加载器通过 `ModuleType` 区分同一标识符的不同导入类型。

启用 `--quickjs-compat` 时，文件导入按路径复用首个成功加载的模块。显式 `type: "json"` 选择 JSON 解析，其他字符串类型沿用文件名推断。动态导入时，JSON 解析失败会撤销本次新加载的依赖图，修正文件后可以重试。模块同步抛错的拒绝报告也遵循 QuickJS 的行为，即使调用方捕获了 `import()` 的异常，进程仍可报告拒绝并以状态 1 退出。`--no-unhandled-rejection` 可关闭该报告。

`ShadowRealm` 提供独立的全局绑定和模块记录。求值和导入允许跨域传递原始值或包装后的可调用对象。

构建 Release 版本后，以下命令将命令行工具、静态库和公共头文件安装到 `build/install`。

```sh
cmake --install build/release --prefix "$PWD/build/install"
```

使用支持 AddressSanitizer 和 UndefinedBehaviorSanitizer 的 Clang 或 GCC 时，可用以下命令构建调试版本。

```sh
cmake --preset sanitize
cmake --build --preset sanitize
```

### 预编译脚本和模块

`rockjsc` 把脚本、静态模块依赖和数据模块编译成 rockjs 自有的字节码映像。默认输出可执行文件，链接时需要 C++20 编译器和同版本的静态库。生成的程序可直接运行。对动态导入或 Worker 用到的 JavaScript 模块，可多次指定 `-D`。没有打包的运行时请求仍通过文件系统解析。

```sh
printf 'export const answer = 42;\n' > value.mjs
printf 'import {answer} from "./value.mjs"; print(answer);\n' > main.mjs
build/release/rockjsc -o demo main.mjs
./demo
build/release/rockjsc -e -o main.c main.mjs
cc -std=c11 -c main.c -o main.o
c++ -pthread main.o build/release/librockjs_engine.a -o demo-c
./demo-c
```

`-c` 只生成字节数组及大小，`-N` 和 `-p` 设置名称和前缀。C 宿主使用 [rockjs_run_embedded](include/rockjs/embedded.h) 执行数组。`-e` 另生成入口函数。多个入口文件按顺序在同一个全局环境执行。`--backend=stack` 选择栈后端，`--keep-source` 保留函数源文本，`-s` 去掉调试位置和源码，`-x` 切换浮点常量和校验值的字节序。

在 `rockjsc` 上使用 `--quickjs-compat` 会将兼容模式保存在映像中。入口脚本、模块、Worker 以及运行时的 `eval` 和 `Function` 采用同一模式。未指定该选项时仍使用标准模式。

程序映像以 6 个 ASCII 字节 `rockjs` 开头，随后是类型标记 `P` 和版本字节。运行时支持版本 `0x01` 和 `0x02`，两者分别使用一个和两个字节记录所需特性。只有包含记录求和、队列消费求和或轮转优化的映像才会使用版本 `0x02`。仅支持版本 `0x01` 的运行时会拒绝加载这些映像。部署新映像时需同步更新静态库。

映像只供可信构建流程嵌入程序。版本和校验值可以发现意外损坏，运行库不会验证外部字节码的指令安全性。映像与 QuickJS 的字节码和 C 接口不兼容。

### 嵌入 C++ 程序

嵌入程序包含 `rockjs/engine.hpp` 并链接 `rockjs_engine`。通过 CMake `add_subdirectory` 接入时，RockJS 沿用上层工程的 RTTI 设置。宿主与引擎都要实例化公共异常类型，因此单独设置编译选项时要让两边的 RTTI 模式一致。独立构建的 Release 程序和测试继续关闭 RTTI。

每次调用 `run` 都创建独立的全局环境。输出写入调用方提供的流，未捕获的脚本异常通过 `rockjs::Error` 返回宿主。

```cpp
#include <rockjs/engine.hpp>
#include <iostream>

int main() {
    rockjs::run("print(6 * 7)", "example.js", std::cout);
}
```

宿主也可以通过 `runWithOptions` 选取后端、接收分派计数以及指定是否报告未处理的 Promise 拒绝。设置 `RunOptions::hostModules` 可以在嵌入环境中启用原生模块导入。脚本调用 `std.exit` 时，嵌入程序可捕获 `rockjs::HostExit` 并读取退出状态，也可设置 `RunOptions::exitProcess` 接收退出请求。

`rockjs::Context` 在多次调用之间保留全局绑定、内建对象和模块实例。`compile` 与 `compileModule` 生成可在同一 Context 内执行的句柄。宿主通过 `RunOptions::moduleLoader` 提供静态和动态导入的解析与加载回调。指定稳定模块标识可让导入别名复用同一个模块实例。

C++ 宿主可通过 `makeArrayBuffer` 将字节移入 JavaScript 缓冲区，或用 `allocateArrayBuffer` 申请清零的普通或可调整大小的缓冲区。`adoptArrayBuffer` 可直接接管宿主分配的固定长度缓冲区，由传入的释放函数负责释放。`detachArrayBuffer` 可分离可变 ArrayBuffer 并立即使其视图失效。`copyArrayBuffer` 读取快照，`writeArrayBuffer` 按偏移写入并检查范围。后两种方法也支持 SharedArrayBuffer，共享字节访问使用缓冲区现有的同步机制。

`viewArrayBuffer` 与 `editArrayBuffer` 借用普通 ArrayBuffer 的字节，可分别读取和修改。借用期间需要保留缓冲区的 `ValueHandle`，调整大小、分离或转移后需要重新获取视图。不可变 ArrayBuffer 提供只读视图。

`allocateSharedArrayBuffer` 创建清零的共享缓冲区，传入上限可允许增长。`adoptSharedArrayBuffer` 直接接管外部字节作为固定长度共享缓冲区。最后一个共享引用释放时调用释放函数，该函数可能在其他线程执行。宿主通过 `copyArrayBuffer` 和 `writeArrayBuffer` 读写共享缓冲区。[C++ 嵌入接口](include/rockjs/engine.hpp)

`typedArrayBuffer` 返回 TypedArray 的底层缓冲区句柄、字节偏移、当前字节长度和单个元素的字节数。`initialByteLength` 对应 QuickJS 原生接口返回的初始字节长度，访问时使用当前的 `byteLength`。读取时不会调用 JavaScript getter。缓冲区大小变化后需要重新查询。

`makeTypedArray` 使用指定类型的内建构造器，支持元素数量、迭代对象和底层缓冲区等常规构造参数。`makeDate` 接收 Unix 纪元毫秒数，使用 JavaScript Date 的截断和范围规则。[C++ 嵌入接口](include/rockjs/engine.hpp)

`serializeValue` 和 `deserializeValue` 默认使用 rockjs 的版本化归档格式，也可显式指定 `rockjs::ValueArchiveFormat::Rockjs`。在其他 Context 中重建值时，归档保留循环引用、UTF-16 字符串和 TypedArray 对底层缓冲区的共享关系。

值归档以 6 个 ASCII 字节 `rockjs` 开头，随后是类型标记 `V` 和版本字节 `0x01`。`deserializeValue` 会拒绝旧格式的值归档。

这两个方法也接受 `rockjs::ValueArchiveFormat::QuickJSBinaryJsonV5`，可与 QuickJS 2026-06-04 的 Binary JSON 交换数据值。格式支持普通对象、数组、BigInt、日期、装箱原始值、ArrayBuffer 和 TypedArray。跟踪长度的视图按写入时的元素数恢复为固定长度视图。字节码和原生句柄仍有兼容缺口。

`Context::evaluateScript` 返回脚本完成值。宿主可用 `getProperty` 和 `setProperty` 读写属性，用 `call` 指定调用接收者，用 `construct` 指定构造目标。`makeFunction` 将 C++ 回调公开为 JavaScript 函数。回调可以读写属性、调用函数和构造对象，Promise 任务在最外层执行返回前处理。Context 可创建 `undefined`、`null`、对象、布尔值、数字和 UTF-16 字符串的值句柄。`ValueHandle` 在所属 Context 开放期间保活对应 JavaScript 值，并提供 `kind`、`asBoolean`、`asNumber` 和 `asString`。值句柄和 Context 在所属线程使用。[C++ 嵌入接口](include/rockjs/engine.hpp)

当宿主需要读取一批记录时，`Context::visitDataRecords(array, visitor)` 先检查整个数组。它支持连续的普通对象数组，按插入顺序提供每行自身可枚举的字符串字段。字段值可为 `undefined`（`std::monostate`）、`null`、布尔值、双精度数或 UTF-8 字符串。字段名和 `span` 只在本次回调内有效，宿主可移走字符串值。不要在回调内重新执行同一个 Context。回调抛出的异常直接传给宿主。

遇到代理、访问器、空洞、整数索引属性、嵌套对象或不支持的存储布局时，返回 `false`，既不执行脚本也不调用回调。宿主这时可按原有顺序使用 `getPropertyAtIndex`、`ownPropertyKeys` 和 `getPropertyByKey` 逐项读取。空数组返回 `true` 且不调用回调。

`Context::makeRealm` 创建拥有独立全局环境和内建原型的 Realm。用 `globalObject(realm)` 取得该 Realm 的全局对象，用 `evaluateScript(realm, source)` 执行脚本。同一 Context 的 Realm 可交换值句柄，并共享 Promise 作业队列。[C++ 嵌入接口](include/rockjs/engine.hpp)

`evaluateScriptWithThis` 允许宿主指定脚本顶层的 `this`，并可同时指定 Realm。严格脚本保留传入的值，非严格脚本按 JavaScript 规则转换接收者，脚本声明继续写入选定 Realm 的全局环境。

`getPropertyAtIndex` 和 `setPropertyAtIndex` 用有符号 64 位整数访问精确的十进制属性键，保留超出 JavaScript `Number` 精确整数范围的低位。数组索引可直接使用引擎的索引访问路径。[C++ 嵌入接口](include/rockjs/engine.hpp)

嵌入宿主可将 `RunOptions::drainJobs` 设为 `false`，通过 `hasPendingJobs` 检查队列、用 `executePendingJob` 执行单个 Promise 作业，并在自己的事件循环检查点调用 `checkUnhandledRejections`。`Context::globalObject` 返回当前全局对象。[C++ 嵌入接口](include/rockjs/engine.hpp)

宿主可用 `makeBigInt64` 和 `makeBigUint64` 直接创建保留全部 64 位精度的 BigInt。`makeBigInt` 接收 UTF-16 整数文本，支持十进制以及 `0x`、`0o`、`0b` 前缀。[C++ 嵌入接口](include/rockjs/engine.hpp)

`Context::enqueueJob()` 将可调用对象及参数放入同一个作业队列。作业按排队顺序运行，执行后通过宿主原有的异常接口报告抛出的值。

`Context::promiseStatus()` 直接读取原生 Promise 的状态和结果。`Context::setPromiseRejectionTracker()` 可观察尚无处理器的拒绝，以及拒绝后首次注册处理器的事件。追踪回调可保留收到的句柄，且与默认的未处理拒绝报告开关独立。[C++ 嵌入接口](include/rockjs/engine.hpp)

`Context::makePromiseCapability()` 返回原生 Promise 和对应的 `resolve`、`reject` 函数句柄。宿主可在自己的事件循环中完成操作，再用 `Context::call` 交付结果。Promise 默认随最外层执行处理作业，也可由宿主逐个驱动。

`Context::registerNativeModule` 可将同一 Context 中的值和 C++ 函数注册为模块导出。`Context::evaluateModule` 返回模块的求值 Promise，配合手动 Promise 作业接口可驱动顶层 `await`。[C++ 嵌入接口](include/rockjs/engine.hpp)

向 `registerNativeModule` 和 `compileModule` 传入 Realm，可以在该 Realm 中注册和编译模块。每个 Realm 单独解析模块标识符并保存模块实例。编译后的模块句柄保活其 Realm，供 `run` 和 `evaluateModule` 使用。

宿主可用 `moduleName` 读取模块标识符、用 `getModuleNamespace` 查看实时导出、用 `getModuleImportMeta` 读取或预先配置模块的元数据。这些操作不会求值模块或运行队列中的作业。读取尚未初始化的导出会抛出 JavaScript ReferenceError。

`setNativeModuleExport` 更新原生模块已注册的导出值。同一 Realm 中的导入绑定、重新导出和已存在的命名空间都会看到更新。该方法也可从宿主回调调用。

向 `registerNativeModule` 传入可调用的初始化函数，可在首次求值时设置实时导出。初始化只运行一次，失败会保留拒绝原因。宿主用 `setNativeModulePrivateValue` 和 `getNativeModulePrivateValue` 为每个 Realm 中的原生模块保存或读取一个值。未设置时返回 JavaScript 的 `undefined`。

`linkModule` 检查依赖和导出绑定，保留待执行的作业，模块主体等到求值时才运行。`importModule(referrer, specifier)` 以指定的来源解析模块并返回导入 Promise。传给自定义加载器的来源和模块标识符保留原始字节。这些接口有指定目标 Realm 的用法。

宿主可通过 `hasProperty`、`hasPropertyByKey` 查询自有或继承属性，并用 `deleteProperty`、`deletePropertyByKey` 请求删除。查询原始值时返回 false。删除被拒绝时也返回 false，调用方可请求以 JavaScript 异常报告拒绝。代理和键转换产生的异常通过 `ScriptException` 传给宿主。

`getOwnPropertyDescriptor` 和 `getOwnPropertyDescriptorByKey` 查询对象的自有描述符。返回值保留数据属性的值与可写性，或访问器的 getter 与 setter 句柄，也包含可枚举和可配置标记。缺失属性返回 `std::nullopt`，访问器函数只在宿主显式调用时执行。`defineProperty` 和 `definePropertyByKey` 将 JavaScript 描述符应用到对象，保留描述符字段的读取顺序和代理陷阱。拒绝时返回 false，调用方也可请求抛出 `ScriptException`。

宿主可将 C++ `PropertyDescriptor` 直接传给 `defineOwnProperty` 或 `defineOwnPropertyByKey`。接口校验句柄所属的 Context 和访问器的可调用性，保留键转换、代理定义陷阱和异常值。[C++ 嵌入接口](include/rockjs/engine.hpp)

`ownPropertyKeys` 按 JavaScript 顺序返回对象的自有字符串键和符号键，支持按类型和可枚举性筛选，并保留代理的枚举结果与异常。

`isExtensible` 和 `preventExtensions` 查询并限制对象的扩展性，包括代理陷阱。传入原始值或扩展限制被拒绝时返回 false。

宿主可用 `getPrototype` 和 `setPrototype` 查询及修改原型，代理的陷阱与异常按 JavaScript 语义处理。无原型和空值的查询返回 `null`。`isInstanceOf` 按 `instanceof` 规则执行，支持 `Symbol.hasInstance` 和代理陷阱，并保留脚本抛出的值。`isError` 直接检查对象的 Error 内部类型。

`parseJson` 读取 UTF-8 文本，可选择标准或扩展 JSON 语法。`stringifyJson` 返回 JavaScript 值句柄，支持替换函数、属性列表、缩进以及对象的 `toJSON`。

`ScriptException` 保留脚本抛出的值。诊断读取错误对象的数据字段，宿主随后可以按需检查原始异常。

宿主可通过 `toBoolean` 读取 JavaScript 真值，通过 `toNumber`、`toString` 和 `toPropertyKey` 应用 JavaScript 类型转换。后两项返回值句柄，属性键转换保留 Symbol 的身份。转换触发脚本异常时，`ScriptException` 保留抛出的值。

宿主可用 `toInt32`、`toUint32`、`toInt64` 和 `toBigInt64` 将结果截断并按目标位宽取模。`toInt64(value, true)` 也接受原始 BigInt。`toIndex` 将结果检查为 0 至 2⁵³ − 1 的索引。数值转换保留 JavaScript 的强制转换顺序和异常值。

`makeUtf8String` 从字节序列创建字符串，保留嵌入的 NUL 和代理码元。`toUtf8` 应用 JavaScript 字符串转换并返回字节序列，可指定 CESU-8 逐个编码 UTF-16 码元。

宿主可用 `makeArray(items)` 从同一上下文的值句柄创建数组，单个数字也作为元素。`isArray` 会沿代理链判断，遇到已撤销的代理时抛出携带 JavaScript TypeError 的 `ScriptException`。`strictEqual`、`sameValue` 和 `sameValueZero` 分别采用 `===`、`Object.is` 和 `Set` 的相等规则，均不触发类型转换。

宿主可用 `makeBigInt` 从文本创建 BigInt，使用 `asBigIntString` 读取十进制文本。`makeSymbol` 支持省略描述，`symbolDescription` 保留未提供描述和空字符串的区别。`getPropertyByKey` 和 `setPropertyByKey` 接收值句柄作为键并应用 JavaScript 的属性键转换。[C++ 嵌入接口](include/rockjs/engine.hpp)

`Context::ScriptException::value()` 可读取运行或属性操作抛出的 JavaScript 值。宿主回调使用 `Context::throwValue` 将所属 Context 的值抛给脚本，脚本可在 `catch` 中接收同一个对象或原始值。[C++ 嵌入接口](include/rockjs/engine.hpp)

`Context::collectGarbage()` 可从宿主请求垃圾回收。宿主回调中的请求延迟到下一个能安全扫描堆根的执行点，仍持有的 `ValueHandle` 会保活对应值。[C++ 嵌入接口](include/rockjs/engine.hpp)

**嵌入端内存限额与 GC**　每个 `Context` 从创建起独立记账，默认不限额并使用自适应 GC。下例在创建时设置 16 MiB 预算和 512 KiB 回收阈值，随后在两次求值之间调整配置。

```cpp
rockjs::RunOptions options;
options.memoryLimit = 16 * 1024 * 1024;
options.gcThreshold = 512 * 1024;
rockjs::Context ctx(std::cout, options);
try {
    ctx.run("new Uint8Array(32 * 1024 * 1024)");
} catch (const rockjs::MemoryLimitExceeded &) {
    ctx.collectGarbage();
    const auto usage = ctx.memoryUsage();
    std::cout << usage.allocatedBytes << " / " << usage.memoryLimit
              << " peak " << usage.peakAllocatedBytes << " GC " << usage.gcCount << '\n';
}
ctx.setMemoryLimit(24 * 1024 * 1024);
ctx.setGCThreshold(0);
```

- `memoryLimit` 和 `setMemoryLimit(bytes)` 以字节为单位，传入 0 取消限额。新上限低于当前计费量时，调用抛出 `rockjs::MemoryLimitExceeded` 并保留原限额。所有 Realm 和子 Worker 共用所属 Context 的同一预算。一次性入口 `runWithOptions` 和 `checkWithOptions` 各自使用独立预算。
- `gcThreshold` 和 `setGCThreshold(bytes)` 控制下一轮自动回收。引擎按对象和后备存储的分配压力估算，以 64 字节为单位向上取整，到达阈值后在安全点回收。0 恢复自适应策略。自动模式按存活对象的数量、类型和剩余内存调整回收间隔。连续两次回收后仍保留大量字符串时，下一轮最多增加 2,048 个计费单位（约 128 KiB），且增量不超过剩余额度的 1/64。收紧内存上限会同步缩短过长的自动回收间隔，手动指定的回收阈值保持不变。计费单位用于调度回收，实际分配仍受内存上限约束。新 Worker 继承创建时的阈值，之后各堆独立回收。调整阈值不会修改内存限额。
- 在宿主仅创建或读写值的循环中，引擎也会在外层操作入口检查回收阈值。回调重入时不会在构建对象的中途回收。显式调用 `collectGarbage()` 会释放短字符串和小整数转字符串的缓存，活跃脚本和宿主句柄仍持有的值保持有效。回调内的回收请求会推迟到下一个安全点。
- 初始化、编译或运行时预算不足会抛出宿主异常 `rockjs::MemoryLimitExceeded`，脚本里的 `try/catch` 无法拦截。扩容失败保留原缓冲区及其内容。已执行的脚本副作用会保留，宿主可释放句柄、回收或提高限额后再执行。超限不会强制在分配现场执行 GC。底层分配器失败仍走原有的 `std::bad_alloc` 或相应内建函数的脚本错误路径。
- `memoryUsage()` 在所属线程返回[内存快照](include/rockjs/memory_usage.hpp)。`allocatedBytes` 是当前计费字节，包含待回收对象及保留的堆页。`peakAllocatedBytes` 记录预算预留的历史峰值。`memoryLimit` 是当前上限。这三个值包含 Worker。`gcCount`、`gcThreshold`、`heap` 和程序记录计数描述当前引擎实例，堆容量与 CLI `--dump` 共用统计口径。

预算覆盖解析和编译的 PMR 临时存储、源码存储、函数字节码、堆页和单独分配的堆对象、字符串后备存储、BigInt 数字、属性表、数组元素、Map 和 Set 的主要存储、普通及共享缓冲区，以及 Worker 消息的主要数据。接管的外部缓冲区按传入长度计费，转入的向量按容量计费，共享存储只计一次，最后一个持有者释放后退回预算。延迟复制的切片在实际复制时增加计费。

进程峰值 RSS 需单独测量。预算未覆盖宿主输入输出和回调、原生线程栈、分配器元数据、系统库内部开销，以及部分使用普通 C++ 容器的辅助表、属性名、正则表达式和临时工作区。需要限制整个进程内存时，应另行配置操作系统的进程资源限制。

可选的 `RunOptions::memoryResource` 接受 `std::pmr::memory_resource*`，用于引擎的 PMR 存储。缓冲区等直接分配的存储仍走原分配路径并单独计费。资源由宿主持有，须存活到 Context 销毁或一次性调用结束。启用 Worker 时应使用线程安全的资源。嵌入库保留宿主的全局分配器。

`Context::setStackSize()` 可在两次求值之间更新整个 Context 的脚本栈字节限制，传入 `0` 恢复平台默认保护策略。[C++ 嵌入接口](include/rockjs/engine.hpp)

`makeConstructor` 将 C++ 回调公开为 JavaScript 构造函数。回调接收实际的 `new.target`，并返回实例对象。`makeObject(prototype)` 可指定实例原型，也可传入 `null` 创建无原型对象。宿主通过 `isCallable` 和 `isConstructor` 检查值的调用及构造能力，检查过程不会运行 JavaScript。

宿主通过 `registerHostObjectType` 建立类型，用 `makeHostObject` 将 C++ 数据与 JavaScript 对象绑定。`hostObjectData` 按类型读取数据。`setHostObjectReferences` 指定该对象持有的 JavaScript 值，垃圾回收会沿这些引用遍历，并能回收失去外部引用的循环。

`setHostObjectPrototype` 可在根 Realm 或指定 Realm 设置宿主类型的原型值，`hostObjectPrototype` 返回该 Realm 保存的值。配置仅影响之后创建的对象，单次构造仍可传入显式原型。默认使用当前 Realm 的 `Object.prototype`。注册时传入 `HostObjectPrototype::Null` 可使用与 QuickJS 宿主类一致的初始空原型。保存的原型值如果是原始值，新实例使用空原型。

脚本可从 `bjson` 或兼容入口 `./bjson.so` 导入内建 Binary JSON 模块。`write(value, references)` 返回 ArrayBuffer，`read(buffer, offset, length, references)` 解码所指定的字节区间。开启 `references` 可在往返时保留对象身份、循环引用和共用的缓冲区。嵌入宿主通过 `RunOptions::hostModules` 启用该模块。

### 限制一次脚本调用的执行时间

`rockjs::InterruptDeadline` 通过 `RunOptions::interruptFlag` 请求中断。在拥有 Context 的线程上设定时限，标志的生命周期要覆盖 Context 和所有使用它的调用。脚本执行到中断检查点时会抛出 `rockjs::HostInterrupt`。

```cpp
#include <rockjs/engine.hpp>
#include <rockjs/interrupt_deadline.hpp>
#include <iostream>

int main() {
    std::atomic<bool> stop{false};
    rockjs::RunOptions options;
    options.interruptFlag = &stop;
    rockjs::Context js(std::cout, options);
    try {
        rockjs::InterruptDeadline limit(stop, std::chrono::milliseconds(50));
        js.evaluateScript("for (;;) {}");
    } catch (const rockjs::HostInterrupt &) {
        std::cout << "timeout\n";
    }
    rockjs::InterruptDeadline next(stop, std::chrono::seconds(1));
    return js.evaluateScript("6 * 7").asNumber() == 42 ? 0 : 1;
}
```

新的外层调用会重置标志。嵌套调用遵守较早的截止时间，同一标志上未处理的中断仍然有效。非正时长立即请求中断。等待外部资源的原生回调需要自行检查标志。启用 AST 时，可把同一标志传给 `rockjs::ast::install(js, &stop)`。

## 可选的语法树接口

配置 `-DROCKJS_ENABLE_AST=ON` 后，`rockjs_engine` 提供 `<rockjs/ast.hpp>`。默认关闭。编译器和源码分析工具各自实例化同一套语法规则，正常执行脚本时无需创建额外的源码位置表。只在调用 `install` 的 Context 中注册 JavaScript 接口。

```cpp
#include <rockjs/ast.hpp>
#include <iostream>

auto tree = rockjs::ast::parse("let n = first + second", {.preserveParens = true});
for (const auto &statement : tree.root().children("body"))
    std::cout << statement.typeName() << ' ' << statement.source() << '\n';
rockjs::ast::freeReferences(tree.root(), [](const auto &ref, bool shorthand) {
    std::cout << ref.name() << ' ' << ref.start() << ' ' << shorthand << '\n';
});
rockjs::Context ctx(std::cout);
rockjs::ast::install(ctx);
```

`Tree` 持有源码和语法节点。节点视图、迭代器及字符串视图的有效期与树相同。`child(field)` 返回第一个匹配子节点或空指针。`walk` 按前序遍历。`freeReferences` 按源码顺序报告未被词法声明遮蔽的标识符。布尔参数标记对象简写，方便调用方在改写时保留属性名。分析不模拟动态的 `eval` 和 `with` 名字查找。

```js
const ast = RockJS.ast
const source = "中文{ (a + b) }"
const expr = ast.parseExpressionAt(source, 3, {preserveParens: true})
const code = source.slice(expr.start, expr.end) // (a + b)
ast.walk(ast.parse("let n = 1"), node => { /* node.type, node.start, node.end */ })
```

- `parse` 接受脚本，`parseExpressionAt` 从指定位置读取单个表达式。两者进行语法和上下文检查，不执行输入。节点类型与子字段采用 ESTree 的常用命名。语法版本跟随 RockJS，当前接口不提供模块、注释和 token 列表。正则字面量提供 `raw` 和 `regex`，`value` 为 null。
- `assignmentEnd(source, offset)` 在顶层逗号之前结束，可用于读取参数列表中的一个值。`blockEnd(source, offset)` 从左花括号读取完整语句块，返回右花括号之后的位置，识别注释、正则和模板字符串中的嵌套结构。两个接口都只解析边界，宿主仍需对最终脚本执行上下文检查。
- `freeReferences(source)` 返回按源码位置排序的自由标识符数组。每项包含 `name`、`start`、`end` 和标记对象简写的 `shorthand`，无需将整个脚本的 AST 导出到 JavaScript。
- `expressionEnd` 只读取表达式边界，包含外层括号。嵌入式语言可在生成完整脚本后统一检查上下文，省去构造和导出表达式树的开销。
- 区间为左闭右开。C++ 的位置使用 UTF-8 字节偏移，JavaScript 的位置使用 UTF-16 码元偏移。语法错误通过 `ParseError` 或 `SyntaxError` 返回，行号从 1 起，列号从 0 起。
- C++ 调用可通过 `Options::interrupt` 传入中断标志。传给 `install` 的标志必须在 Context 存活期间有效。向 JavaScript 导出整棵树会产生额外对象，批量源码处理建议直接使用 C++ 视图。

## 实现

| 模块 | 职责 |
| --- | --- |
| `src/frontend` | 扫描源码和模板插值，解析表达式、语句及绑定模式，生成语法树 |
| `src/bundle` | 读写可信程序映像、模块依赖、源码区间和执行计划 |
| `src/compiler` | 解析绑定位置，生成作用域、异常处理和控制流字节码，计算基本块栈深，生成栈帧计划和寄存器指令，识别可直接计算的数值表达式与循环 |
| `src/vm` | 栈和寄存器字节码分派、下标循环执行、调用帧、词法环境、严格模式尾调用、异常展开、生成器帧的暂停与恢复、异步迭代请求队列和堆根管理 |
| `src/runtime` | 值和对象、类型转换、属性描述符、原型、追踪回收，以及集合、Promise、数值、日期、JSON、正则和宿主库 |
| `include/rockjs`、`src/engine.cpp` | 对宿主公开的执行及语法检查接口 |
| `src/cli` | 文件、标准输入、命令行参数和退出状态 |

仅在参数满足运行时守卫时，数字叶函数才能直接读取调用参数。字符串拼接、对象转换、缺少实参时继承的索引访问器等情形会执行完整字节码。普通函数调用可复用无逃逸的环境和操作数栈。编译器为连续数组遍历、重复覆盖写入和低次 BigInt 多项式递推生成循环计划。执行前检查绑定、属性和内建方法，可能触发用户代码时回到原字节码。普通对象按属性添加顺序共享槽位布局，自定义访问器和复杂描述符使用属性表。集合保留插入顺序。连续的整数、BigInt 和十进制字符串键可直接定位到槽位，混合键和重新插入的键使用哈希索引。回收器收集可达的弱集合，按存活键迭代标记其值。

在满足地址范围条件的 macOS 构建上，数值和带类型标记的引用均占 8 字节。需要独立标记的构建可指定 `-DROCKJS_WIDE_VALUES=ON`。DataView 支持固定长度 ArrayBuffer 的非对齐读写、大小端、Float16 和 64 位 BigInt。Float16Array、BigInt64Array 和 BigUint64Array 可与 DataView 共用缓冲区。WeakRef 支持对象和未注册的 Symbol。

普通对象和数组按页分配，小对象可内联存储三个元素。常量数组共享不可变元素存储，写入时复制。编译器可将普通函数的局部变量、临时值和实参放入同一寄存器窗口，并验证控制流汇合处的栈深。窗口内的属性访问遇到访问器时，直接在当前指令调用通用属性操作。

无形参映射的窗口函数可直接从调用帧读取 `arguments.length` 和有效整数下标。当脚本使用对象身份、读取其他属性或向外传递 `arguments` 时，解释器创建普通的 arguments 对象并更新活动别名。

编译器将以实参或接收者起始的连续字段读取编码为读取步骤。执行器可以沿当前对象读取普通数据槽、数组长度或有效下标，并转发到已验证的只读方法。访问器、索引转换或空洞会触发字节码回退。

Object.fromEntries、Object.groupBy 与 Map.groupBy 使用运行时的迭代器实现，覆盖符号键、键转换和异常时关闭迭代器。对输入相同、只构造新字面量的小型递归函数，执行器可复制先前生成的子树，保持每个新对象的独立身份。

普通对象在需要属性描述符或稀疏索引时分配额外存储。静态属性布局在对象字面量和小型构造函数之间复用。集合循环在运行时验证方法、品牌、键和绑定；守卫失效时，从尚未执行的操作恢复解释。对象剩余解构支持字符串和符号属性、计算键及默认值。

类声明和类表达式支持继承、普通方法、访问器、字段、静态初始化块和词法私有名。基类及派生类构造调用保留 `new.target`，`Reflect.construct` 支持显式的新构造目标。

普通对象、数组与各种内建对象共享属性与原型逻辑。 `Reflect.get` 和 `Reflect.set` 支持显式接收者。`Reflect.defineProperty` 对不能应用的属性变更返回布尔值，并传播用户代码抛出的异常。迭代器、缓冲区、视图、集合和绑定函数的内部状态由各自的类型持有并参与垃圾回收。转发方法在确认使用内建 `apply` 后可直接传递实参，通用调用支持访问器、类数组和映射参数。
