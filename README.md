# Eir

> Erlang 的灵魂，LLVM 的肉身。
>
> 一门用 C++17 + LLVM 18 实现的、原生编译的 Actor 语言。
> 保留 Erlang 的进程、消息、不可变数据、模式匹配与 let-it-crash，
> 同时把调度单位从 BEAM 字节码指令换成真正的机器码。

Eir（读作 “air”，北欧神话中的治愈女神）目前是一个**可运行的 0.2 原型**：
`.eir` 源码 → LLVM IR → 目标文件 → 链接 `libeirrt.a` → 独立原生可执行文件。
不是伪代码，也不是解释器。

0.2 相比 0.1 的关键变化：

- **每进程精确 mark-sweep GC**：显式根帧，不扫描 C 栈，不移动对象
- **link / supervision 原语**：`spawn_link`、`link`、`unlink`、`trap_exit`、`EXIT` 消息
- **多模块编译**：`mod:fun(...)` 远程调用，统一 atom 表，导出检查
- **稳定导出函数槽**：远程调用通过可写槽 + 原子 load，提供热更新接缝

---

## 1. 快速开始

依赖（Ubuntu/Debian）：

```bash
sudo apt install llvm-18-dev cmake g++ make
```

构建：

```bash
cd ~/eir
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

运行单模块：

```bash
./build/eir run examples/hello.eir
./build/eir run examples/pingpong.eir
./build/eir run examples/features.eir
./build/eir run examples/args.eir -- one two
```

运行多模块：

```bash
./build/eir run examples/multi/app.eir examples/multi/math.eir
./build/eir run examples/multi/math.eir examples/multi/app.eir -main app
```

入口模块：默认自动寻找唯一包含 `main/0` 或 `main/1` 的模块；
有多个入口时必须显式 `-main <module>`。

GC 调试：

```bash
EIR_GC_TRACE=1 ./build/eir run examples/gc.eir
```

测试：

```bash
./tests/run_tests.sh ./build/eir ./examples
# 或
ctest --test-dir build --output-on-failure
```

`ctest` 同时包含运行时热更新槽单元测试和完整语言 smoke test。

编译成独立可执行文件：

```bash
./build/eir build examples/hello.eir -o hello
./hello
```

查看 LLVM IR：

```bash
./build/eir emit-llvm examples/pingpong.eir -o /tmp/pingpong.ll
```

调度器数量（默认等于 CPU 核数）：

```bash
EIR_SCHEDULERS=4 ./build/eir run examples/pingstress.eir
```

---

## 2. 语言速览

### 2.1 Hello

```erlang
-module(hello).
-export([main/0]).

main() ->
    println(hello),
    println({eir, 1 + 2}),
    println([1, 2, 3]).
```

### 2.2 模式匹配、守卫、尾递归

```erlang
-module(fact).
-export([main/0, fact/1]).

fact(0) -> 1;
fact(N) when N > 0 -> N * fact(N - 1).

main() ->
    println(fact(10)).
```

### 2.3 进程、消息、选择性 receive

```erlang
-module(pingpong).
-export([main/0, ping/1]).

main() ->
    Self = self(),
    P = spawn(fun() -> ping(Self) end),
    P ! {ping, 41},
    receive
        {pong, X} -> println({pong, X})
    end.

ping(Parent) ->
    receive
        {ping, X} -> Parent ! {pong, X + 1}
    end.
```

### 2.4 Link 与 supervision 原语

```erlang
-module(supervision).
-export([main/0, boom/0]).

boom() ->
    1 / 0.

main() ->
    process_flag(trap_exit, true),
    P = spawn_link(fun() -> boom() end),
    receive
        {'EXIT', P, Reason} -> println({caught, Reason})
    end.
```

- `spawn_link/1` 原子建立父子双向 link。
- 子进程异常退出时，非 trapping 的 link 方收到“待处理退出”并在下一个安全点死亡；
  trapping 的 link 方收到 `{'EXIT', Pid, Reason}` 消息。
- `exit(normal)` 正常退出；非 trapping 的 link 方忽略 normal 信号。
- `link/1`、`unlink/1` 动态管理 link。
- 目前没有 monitor、kill 信号和 OTP supervisor 库；supervision tree 需要用户态循环实现。

### 2.5 多模块与远程调用

`math.eir`：

```erlang
-module(math).
-export([add/2, fib/1]).

add(A, B) -> A + B.
fib(0) -> 0;
fib(1) -> 1;
fib(N) -> fib(N - 1) + fib(N - 2).
```

`app.eir`：

```erlang
-module(app).
-export([main/0]).

main() ->
    println(math:add(20, 22)),
    println(math:fib(10)).
```

```bash
./build/eir run examples/multi/app.eir examples/multi/math.eir
# 42
# 55
```

- 所有模块的 atom 在编译期统一编号。
- 远程调用必须指向 `-export` 中声明的函数。
- 每个导出函数生成一个可写全局函数槽
  `eir_slot_<len>_<escaped-module>_<len>_<escaped-fun>_<arity>`；
  远程调用使用原子 acquire load。
- 热更新基础 API（C 侧）：

```cpp
int eir_register_export(const char* module, const char* fun,
                        int32_t arity, void** slot);
int eir_hot_swap(const char* module, const char* fun,
                 int32_t arity, void* new_impl);
```

`new_impl` 必须遵循 `uint64_t fn(uint64_t arg0, ...)` ABI。
当前还没有动态加载器/版本管理，只有稳定槽和原子替换接缝。

### 2.6 闭包、GC 与显式回收

```erlang
Add = fun(X, Y) -> X + Y end,
Base = 40,
AddBase = fun(X) -> Base + X end,
println(Add(20, 22)),
println(AddBase(2)),
println((fun fact/1)(5)),

garbage_collect(),
println(after_gc).
```

- 每个进程拥有独立堆。
- GC 是精确根、非移动 mark-sweep，带按尺寸 free list 复用。
- 根来源：生成代码的显式根帧、mailbox、进程入口闭包、退出原因。
- 非移动意味着 raw pointer 稳定，不需要更新 SSA 值；代价是没有压缩。

### 2.7 支持的核心子集

- `-module(Name).` / `-export([f/1, ...]).`
- 函数多子句、`when` 守卫
- 变量（大写/`_` 开头）、原子（小写/`'quoted atom'`）
- 整数（61 位小整数）、浮点数、字符串（字符列表）、tuple、list（含 `[H|T]`）
- `+ - * / div rem`、比较、`andalso`、`orelse`、`not`、`!`
- `=` 模式绑定（Pattern 使用精确相等）
- `case ... of ... end`
- `receive ... end`（选择性接收，无 `after`）
- `fun(...) -> ... end`、`fun name/arity`
- `spawn/1`、`spawn_link/1`、`link/1`、`unlink/1`、`process_flag/2`
- `self/0`、`send/2`、`println/1`、`print/1`、`exit/1`
- `garbage_collect/0`（`gc/0` 别名）
- `main/0` 或 `main/1` 入口（`main/1` 接收命令行参数）
- `length/1`、`tuple_size/1`、`is_integer/1` 等类型测试
- 跨模块 `mod:fun(...)` 调用

---

## 3. 为什么“更适合 LLVM”

### 3.1 编译管线

```
 .eir × N
  │  Lexer / Parser（手写递归下降）
  ▼
 Program（多个 Module AST）
  │  CodeGen（LLVM C++ API）
  │   - 统一 atom 表
  │   - 跨模块函数表 / 导出槽
  │   - 函数效果分析（是否需要 GC 根帧）
  ▼
 LLVM IR（可读、可优化、SSA）
  │  LLVM O2 pipeline
  ▼
 目标文件 .o
  │  g++ + libeirrt.a
  ▼
 原生可执行文件
```

没有 BEAM 字节码，没有解释器循环，也没有每函数一次的“指令分发”开销。
函数调用直接编译成 LLVM `call`，尾递归使用 `musttail` / `tail`。

### 3.2 64 位 tagged value

所有运行时值都是 `i64`：

| 低位 tag | 含义 | 编码 |
|---|---|---|
| `0b000` | 堆对象指针 | 8 字节对齐 |
| `0b001` | 61 位有符号整数 | `value << 3 \| 1` |
| `0b010` | atom | `id << 3 \| 2` |
| `0b011` | pid | `id << 3 \| 3` |
| `0b100` | 特殊立即数 | `nil = 4` |

小整数、atom、pid 完全不需要堆分配。整数算术在生成的 IR 里直接展开
fast path：tag 检查、移位、`sadd.with.overflow`、范围检查；
只有浮点数或溢出才落到 runtime 慢路径。

### 3.3 每进程堆与精确 GC

```
Process
├── native stack (ucontext, 1 MiB + guard page)
├── mailbox (deque<Value>)
├── heap: 64 KiB chunks + per-size free lists
├── root frames: 指向栈上 i64 槽的指针数组
├── exit reason / pending linked exit
└── fuel (reduction budget)
```

生成函数在需要时建立根帧：

```llvm
roots.desc = alloca [N x ptr]
store ptr %slot0, ...
%token = call i64 @eir_roots_enter(ptr %roots.desc, i64 N)
call void @eir_gc_point()
call void @eir_tick()
...
call void @eir_roots_leave(i64 %token)
ret i64 ...
```

GC 流程：

1. 持有进程堆锁（阻止其他进程向此堆拷贝消息）；
2. 从根帧、mailbox、进程入口闭包、退出原因出发，精确 mark；
3. 线性 sweep 每个 chunk：
   - 存活对象清除 mark bit；
   - 垃圾对象变成按其大小分桶的 free block；
4. 重置分配计数，下一轮按存活量调整阈值。

对象**不移动**，所以：

- 不需要更新根槽/SSA 值；
- 不会出现“根已更新但寄存器仍持有旧地址”这一类移动 GC bug；
- 代价是没有压缩，堆高水位可能高于 live bytes。

**函数效果分析**：不是所有函数都付根帧成本。

- `receive`、`garbage_collect`、远程/间接调用、已知会分配或调用 GC 函数的函数 → 建立根帧并执行 GC point。
- 纯整数计算函数（如 `fib`、尾递归 `sum`）→ 不建立根帧、不执行 GC point，只保留 `eir_tick` 抢占。
- 这使 GC 正确性不牺牲数值热点：`fib(30)` / `sum(1e6)` 保持 0.1 的性能。

### 3.4 调度器

- 默认 `N = CPU 核数` 个工作线程，每个线程有自己的 `ucontext` 调度上下文。
- 进程是用户态绿色线程；`receive` 阻塞只切换上下文，不阻塞 OS 线程。
- 每个函数入口调用 `eir_tick()`；每 10000 次调用让出一次，提供粗粒度抢占。
- 被消息唤醒的进程优先进入**当前调度器的本地队列**（消息局部性），
  新 `spawn` 的进程进入全局队列（利用多核）。
- 本地队列超过 64 个时溢出到全局队列，避免单 worker 饥饿。

### 3.5 选择性 receive

`receive` 被编译成一个谓词函数：

```llvm
define internal i32 @eir_recv_pred_0(i64 %msg, ptr %binds, ptr %outer)
```

- 运行时按 mailbox 顺序取出消息，调用谓词。
- 谓词返回 0（不匹配）或 1-based 子句编号。
- 不匹配的消息原样留在 mailbox 中，实现 Erlang 的选择性接收。
- 谓词执行时不持有 mailbox 锁，避免守卫代码异常导致死锁。
- mailbox 快照与谓词参数都在显式根帧中，谓词内触发 GC 也安全。
- 模式变量先写入 `binds` 数组，匹配成功后再执行子句体。

### 3.6 let-it-crash 与 supervision 原语

每个进程在 trampoline 里 `setjmp`：

```cpp
if (setjmp(p->jump) == 0) {
  run process
} else {
  // eir_raise / eir_exit / linked exit 已设置退出原因
}
```

`eir_raise()` / `eir_exit()` 在进程自己的栈上 `longjmp` 回 trampoline。
主进程崩溃 → 打印原因、退出码 1；普通进程崩溃 → 打印原因、其他进程继续运行。

进程退出时：

1. 在 `g_linksMu` 下取 link 快照，并从所有 peer 的 link 集合中移除自己；
2. 对每个 peer：
   - trapping → 发送 `{'EXIT', Pid, Reason}`；
   - 非 trapping 且 Reason != normal → 设置 `pendingExit`，在目标下一个
     `eir_tick` / `receive` 安全点让目标以同一 Reason 退出；
   - normal + 非 trapping → 忽略；
3. 再通知主进程/清理 registry。

没有 OS 线程被同步杀死；退出信号通过目标进程自己的调度上下文传播。

---

## 4. 性能

本机：9 核 ARM64，LLVM 18.1.3，Release 构建。
下表是**编译完成后的可执行文件运行时间**，不含编译/链接：

| 程序 | 内容 | 时间 |
|---|---|---|
| `fib(30)` | 约 270 万次函数调用 + 整数运算 | ~8 ms |
| `sum(1_000_000)` | 100 万次尾递归 | ~3 ms |
| `pingstress` | 20 万轮双进程消息往返（约 40 万条消息） | ~0.21 s |
| `parallel` | 8 个进程并行各算一次 `fib(30)` | ~18 ms（1 调度器 ~56 ms） |

这些数字不是严谨 benchmark，只用于说明方向：
原生代码 + tagged immediate + 内联整数快路径 + 尾调用，确实能拿到
明显高于 BEAM 解释执行的单线程数值计算性能；Actor 语义仍然保留。

GC 的成本主要落在**有堆分配/阻塞接收**的函数上；纯数值函数通过效果分析
跳过根帧，因此 `fib` 没有为 GC 支付线性开销。

---

## 5. 当前限制（诚实版）

0.2 是**语言与运行时原型**，不是生产级 Erlang 替代品：

1. **GC 是精确的非移动 mark-sweep**
   - 已实现显式根帧、mailbox/退出原因根、按尺寸 free list。
   - 没有压缩、没有 free block 合并；堆高水位可能高于 live。
   - GC 触发点：`receive`、`garbage_collect/0`、效果分析认为有堆分配/GC 调用的函数入口。
   - 如果长循环只通过 `+ - *` 装箱浮点而没有可识别的分配表达式或 GC 调用，
     GC 可能延迟；显式 `garbage_collect()` 可兜底。
   - 根帧按函数帧存活，临时值可能被过度保留到函数返回（保守生命周期，精确根地址）。
2. **整数只有 61 位**：溢出直接抛错，没有 bignum。
3. **多模块已支持，但没有模块初始化/包/接口文件**；跨模块 `fun mod:fun/arity` 未实现。
4. **Link/supervision 是原语级**
   - 有 `spawn_link`、`link`、`unlink`、`trap_exit`、`EXIT` 消息。
   - 没有 `monitor`、`spawn_monitor`、`kill` 信号、link 原因详情；
     内部运行时错误统一以 atom `error` 作为退出原因。
   - 没有 OTP supervisor/gen_server 库；可以在语言里写监督循环。
5. **热更新只有基础**
   - 导出函数槽稳定、远程调用原子 load、C API 可替换实现。
   - 没有动态加载器、版本管理、模块卸载；本地直接调用不会经过槽。
6. **没有分布**：pid 只有本地 id，没有节点 id / TCP 分发。
7. **没有 binary/map**：字符串是字符列表；binary/map 未实现。
8. **`receive ... after`、`try/catch`、`if`、列表推导、位语法**未实现。
9. **动态类型**：没有静态类型检查；`-spec` 尚未支持。
10. **Linux-only 调度器**：基于 `ucontext` 和 `mmap`。
11. **错误处理**：`longjmp` 会跳过 C++ 析构；只在进程崩溃边界使用，进程即将销毁。
12. **守卫没有强制纯度**：可以调用用户函数，用户函数仍可产生副作用。
    直接写在 guard 里的 `receive`、动态绑定、send、spawn/link/exit/
    process_flag/garbage_collect 会被编译拒绝；通过用户函数间接执行仍可能
    破坏谓词/快照语义。
13. **`-export` 只对远程调用强制检查**；模块内部仍可直接调用任意本地函数。
14. **`main/1` 参数是字符列表列表**，没有 `escript` 风格参数解析。
15. **栈溢出不是进程级异常**：非尾递归耗尽 1 MiB 进程栈会触发 SIGSEGV；
    没有 Erlang 那种 stack overflow 被捕获后只杀死单进程的机制。

这些不是“以后再说”的借口，而是下一阶段明确的工程任务。

---

## 6. 路线图

### 已完成（0.2）

- 每进程精确非移动 mark-sweep GC + free list
- 显式根帧 + 函数效果分析
- `spawn_link` / `link` / `unlink` / `trap_exit` / EXIT 传播
- 多模块编译、远程调用、统一 atom 表
- 稳定导出函数槽 + `eir_hot_swap` C API
- `main/1` 命令行参数
- GC/链接/多模块测试与热更新槽单元测试

### 阶段 3：运行时完整性

- **bignum**：61 位溢出自动提升为堆上大整数
- **binary / bitstring**：`<<"...">>`、匹配、引用计数切片
- **`receive after`**：定时器线程 + deadline 队列
- **monitor / kill / spawn_monitor**
- **GC 改进**：free block 合并、按类型分代、唯一所有权 move、可选压缩
- **guard 纯度检查**

### 阶段 4：系统能力

- 热更新动态加载器：版本化 object、模块卸载、旧进程 code_change
- 分布：`(node, pid, serial)`、TCP 编解码、节点监控
- `register/2`、`whereis/1`、进程注册表
- 追踪/observer：调度事件、消息计数、GC 统计、进程状态导出
- OTP 风格标准库：`gen_server`、supervisor、application、logger

### 阶段 5：类型与极致性能

- **渐进类型**：`-spec` / `-type`，保留动态语义
- 类型驱动去装箱、tuple 拆解、闭包直接调用
- 逃逸分析 / 区域推断；消息 move 取代 copy
- **LLVM statepoint GC**：可移动、精确、与优化器深度整合
- **LLVM ORC JIT**：REPL、热更新、按画像投机优化

---

## 7. 目录结构

```
eir/
├── CMakeLists.txt
├── README.md
├── CHANGELOG.md
├── .github/
│   └── workflows/
│       ├── ci.yml
│       └── release.yml
├── scripts/
│   └── package.sh
├── docs/
│   ├── design.md
│   ├── INSTALL.md
│   └── RELEASING.md
├── src/
│   ├── ast.h
│   ├── lexer.{h,cpp}
│   ├── parser.{h,cpp}
│   ├── codegen.{h,cpp}        # AST -> LLVM IR、效果分析、导出槽
│   ├── error.h
│   └── main.cpp               # CLI / 多文件 / 优化 / 链接
├── runtime/
│   ├── runtime.cpp            # tagged value、GC、调度器、mailbox、link
│   └── eir_hotswap.h          # 导出槽/热替换 C API
├── examples/
│   ├── hello.eir
│   ├── fact.eir
│   ├── pingpong.eir
│   ├── features.eir
│   ├── fib.eir
│   ├── tail.eir
│   ├── crash.eir
│   ├── gc.eir
│   ├── gc2.eir
│   ├── gc3.eir
│   ├── deepeq.eir
│   ├── bigmsg.eir
│   ├── supervision.eir
│   ├── linkkill.eir
│   ├── linkdead.eir
│   ├── linknormal.eir
│   ├── pingstress.eir
│   ├── parallel.eir
│   ├── args.eir
│   ├── edge.eir
│   └── multi/
│       ├── app.eir
│       └── math.eir
└── tests/
    ├── run_tests.sh
    └── hotswap_test.cpp
```

---

## 8. 设计取舍：为什么不是“另一个 Elixir”

- **不绑定 BEAM**：Eir 直接生成机器码；这带来启动快、数值计算快、
  与 C ABI/LLVM 生态结合紧密的优点，也意味着要自己实现 GC、调度、
  热更新和分布。
- **不放弃 Erlang 语义**：消息传递仍是异步、拷贝式、选择性接收；
  进程仍然隔离；崩溃仍然局部化；退出信号通过 link 传播。
- **GC 选择非移动**：牺牲压缩换正确性与实现可验证性；先把精确根做对，
  未来再上 statepoint/移动 GC。
- **效果分析而不是全局保守根**：纯数值函数不为 GC 付代价；
  有堆效应的函数才建立根帧。
- **不强加静态类型**：Erlang 的动态模式匹配是它表达力的一部分。
  Eir 先保证语义，再用类型信息做**优化**，而不是用类型限制语言。
- **语法尽量熟悉**：`-module`、子句分号、句号结束、大小写变量，
  Erlang 程序员可以几乎零成本阅读示例。

---

## 9. CI 与发布

- **CI**：`.github/workflows/ci.yml`
  - push `main` / PR 自动运行
  - Release + Debug 构建
  - `ctest` + 完整语言测试（1/8 调度器）
  - 安装前缀 smoke test
  - 打包 smoke test + SHA-256 校验
- **Release**：`.github/workflows/release.yml`
  - 推送 `vX.Y.Z` tag 自动发布
  - 也支持手动 workflow dispatch
  - 产物：
    - `eir-<version>-linux-<arch>.tar.gz`（编译器 + `libeirrt.a` + 头文件 + 文档/示例）
    - `eir-<version>-src.tar.gz`
    - `SHA256SUMS`
  - 版本号与 `CMakeLists.txt` 的 `project(Eir VERSION ...)` 强校验
- **本地打包**：

```bash
./scripts/package.sh 0.2.0
# dist/eir-0.2.0-linux-<arch>.tar.gz
# dist/SHA256SUMS
```

安装/发布流程见 `docs/INSTALL.md` 和 `docs/RELEASING.md`。

---

## 10. 参考与致谢

- Joe Armstrong, *Programming Erlang*
- BEAM VM 的进程/调度/receive 设计
- LLVM Kaleidoscope 教程与 LLVM 18 C++ API
- `ucontext` 绿色线程与 per-process arena 的经典实现

Eir 仍在早期。欢迎把它当作一个“可运行的 Erlang 精神实验”：
先证明语义与架构，再逐步补齐生产级运行时。
