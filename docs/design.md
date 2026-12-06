# Eir 设计文档

版本：0.2（可运行原型）
实现语言：C++17
编译器后端：LLVM 18 C++ API
运行时：Linux + pthread + ucontext

---

## 1. 目标与状态

Eir 同时追求三件事：

1. **保留 Erlang 的精髓**
   - 轻量进程、异步消息、不可变 term
   - 模式匹配、选择性 receive、尾递归
   - 进程隔离、let-it-crash、link/supervision 原语
   - 未来：monitor、热更新、分布

2. **比 BEAM 更高的峰值性能**
   - 原生 AOT 编译
   - 小整数/atom/pid 立即数
   - 整数算术内联 fast path
   - 直接调用 + `musttail`
   - 每进程独立堆与精确 GC

3. **对 LLVM 友好**
   - 所有值统一为 `i64`
   - 结构化 SSA，不依赖 C++ 异常
   - 函数签名简单，便于 inline/tail/未来 statepoint
   - 稳定导出函数槽，为 JIT/热更新留接口

0.2 已实现：

- 精确、非移动、每进程 mark-sweep GC
- 显式根帧 + 函数效果分析
- `spawn_link` / `link` / `unlink` / `trap_exit` / EXIT 传播
- 多模块编译、远程调用、统一 atom 表
- 稳定导出函数槽 + 热替换 C API
- `main/0`、`main/1`
- GC/link/多模块/热槽测试

仍不是生产级 OTP：没有 bignum、binary/map、monitor、分布、动态加载器。

---

## 2. 编译管线

```
.eir × N
  │
  ▼
Lexer ── tokens
  │
  ▼
Parser ── Module AST
  │
  ▼
Program（Module[]）
  │
  ▼
CodeGenerator
  │   - 统一 atom 表
  │   - 跨模块函数表与导出槽
  │   - 函数效果分析（是否需要根帧/GC）
  │   - 生成 @eir_entry / @main / @eir_register_exports
  ▼
llvm::Module
  │
  ├── emit-llvm
  └── TargetMachine → O2 → .o → g++ + libeirrt.a → binary
```

### 2.1 多模块

- CLI 接受多个 `.eir` 文件，CLI 层拒绝重复模块名。
- 所有模块进入同一 `LLVMContext` / `llvm::Module`，atom id 全局统一。
- 每个函数符号：

```text
eir_<len(module)>_<escaped(module)>_<len(name)>_<escaped(name)>_<arity>
```

长度前缀 + 非字母数字 hex 转义保证模块/函数名不会 mangle 碰撞。

- 远程调用 `mod:fun(Args...)` 必须命中 `-export`。
- 同模块本地调用直接 `call`；远程调用通过导出槽。
- 入口选择：
  - `-main <module>` 优先；
  - 否则自动寻找唯一包含 `main/0` 或 `main/1` 的模块；
  - 多个入口但未指定 `-main` → 编译错误。

### 2.2 稳定导出槽

每个导出函数生成：

```llvm
@eir_slot_4_math_3_add_2 = global ptr @eir_4_math_3_add_2
```

远程调用：

```llvm
%fn = load atomic ptr, ptr @eir_slot_4_math_3_add_2 acquire, align 8
%r  = call i64 %fn(i64 %a, i64 %b)
```

- 槽是 ExternalLinkage 可写全局，符号稳定。
- 原子 acquire load 与运行时 release store 配套。
- 生成 `eir_register_exports()` 在 `eir_boot()` 前注册：

```cpp
struct ExportRecord {
  std::string module, function;
  int32_t arity;
  void** slot;
};
```

- C API：

```cpp
int eir_register_export(const char*, const char*, int32_t, void**);
int eir_hot_swap(const char*, const char*, int32_t, void*);
```

- 限制：同模块本地调用仍直接 call，不经槽；动态加载器/版本管理尚未实现。

---

## 3. 值表示

### 3.1 64 位 tagged value

```text
63                                                          3 2 1 0
┌────────────────────────────────────────────────────────────┬───────┐
│                          payload                           │  tag  │
└────────────────────────────────────────────────────────────┴───────┘
```

| tag | 含义 | 编码 |
|---|---|---|
| `000` | heap pointer | 8 字节对齐 |
| `001` | 61 位 signed int | `value << 3 \| 1` |
| `010` | atom | `id << 3 \| 2` |
| `011` | pid | `id << 3 \| 3` |
| `100` | special | `nil = 4` |

### 3.2 对象布局

统一 8 字节头：

```cpp
struct ObjHeader {
  uint32_t type;    // GC 使用最高位作为 mark bit
  uint32_t arity;
};
```

| type | 对象 | 布局 |
|---|---|---|
| 1 | tuple | `+8`: `Value elem[arity]`（空 tuple 最小 16B） |
| 2 | cons | `+8`: head，`+16`: tail |
| 3 | closure | `+8`: `void* thunk`，`+16`: `Value env` |
| 4 | float | `+8`: `double` |
| 5 | binary | `+8`: bytes（最小 16B，当前语言层未构造） |

最小值 16 字节的原因：mark-sweep 回收后，free block 需要在 `+8` 存下一个
free block 指针，同时保留 `+0/+4` 的 `{kObjFree, size}` 头。

---

## 4. 每进程堆与精确 GC

### 4.1 堆

```cpp
struct HeapChunk { unique_ptr<uint8_t[]> data; size_t capacity, used; };

class Arena {
  vector<HeapChunk> chunks;
  unordered_map<size_t, void*> freeLists;  // exact rounded size -> block
  size_t bytesSinceGc;
};
```

- 分配：先按精确尺寸查 free list；否则从最后 chunk bump。
- 释放：GC sweep 把垃圾对象挂到按尺寸分桶的 free list。
- 不移动、不合并、chunk 不缩容；高水位可能高于 live。
- `Heap` 用递归 mutex 保护：
  - 普通分配；
  - 跨进程消息拷贝；
  - GC mark/sweep；
  - 退出信号向目标堆复制原因/EXIT tuple。

### 4.2 根帧

生成函数在需要时建立根帧：

```llvm
%roots.desc = alloca [N x ptr]
store ptr %slot0, ptr %desc0
...
%token = call i64 @eir_roots_enter(ptr %desc, i64 N)
call void @eir_gc_point()
call void @eir_tick()
...
call void @eir_roots_leave(i64 %token)
ret i64 ...
```

运行时：

```cpp
struct RootFrame {
  Value** slots;   // 指向栈上的“槽指针”数组
  uint64_t count;  // 槽数量
};
vector<RootFrame> roots;
```

- `slots[i]` 指向一个栈上 `i64` 值槽；GC 精确 mark `*slots[i]`。
- 根槽在函数 prologue 初始化为 `nil`，随后写入参数/捕获/表达式结果。
- 每个函数调用结束/尾调用前 `roots_leave(token)`。
- 尾调用先 leave 再 transfer；callee prologue 会重新 root 参数。
- mailbox、进程入口闭包、退出原因、待处理 link 退出原因单独作为根。
- `receive` 的 mailbox 快照由运行时临时根帧保护，谓词内触发 GC 也安全。

### 4.3 表达式结果根

为了在任意可能 GC 的调用前保持中间值，`compileExpr` 默认把非立即结果
写入一个根槽：

```cpp
compileExpr(e) = rootValue(compileExprRaw(e))
```

- 立即数（int/atom/pid/nil/常量）不落槽。
- 数组类根（binds/outer/apply args）在 prologue 中按元素注册。
- 这样即使 `{f(), g()}` 中 `g()` 触发 GC，`f()` 的结果仍被精确标记。
- 代价：有根函数会有较多栈槽，且临时值存活到函数返回（保守生命周期）。

### 4.4 函数效果分析

GC 点只出现在需要的地方，避免纯数值函数支付根帧成本。编译期计算每个
**命名函数** 的 `needsRoots`：

初始条件为 true 的情形：

- 表达式含 `receive`；
- 调用 `garbage_collect/0` 或 `gc/0`；
- 远程调用（热替换后可能 GC）；
- 间接调用（闭包/apply，目标未知）；
- 建立 tuple/list/string/float/closure/fun ref（堆分配）；
- 一元 `-`（可能分配 float）；
- `/`（总是返回 boxed float）。

传播：

- 若函数调用一个 `needsRoots` 的本地函数，则它也需要根。
- 固定点迭代直到稳定。

结果：

- `fib/1`、`sum/2` 这类纯整数函数 `needsRoots = false`：不建根帧、不调
  `eir_gc_point`，只保留 `eir_tick` 抢占和 `musttail`。
- `main` 含 tuple/list、receive、garbage_collect 等则建根帧。
- 匿名函数体与 receive 谓词目前一律建根帧（更保守）。

已知边界：纯 `+ - *` 且运行时参数为浮点时可能分配 FloatObj，但静态效果
分析不认为这是堆分配。这样的循环可能需要显式 `garbage_collect()` 回收；
这是性能与保守性的折中，不影响内存安全（只是延迟回收）。

### 4.5 Mark-Sweep

```text
collectGarbage(Process* p):
  lock p->heap
  mark:
    root frames
    mailbox
    process closureEntry
    exitReason / pendingExitReason
    worklist trace tuple/cons/closure env
  sweep:
    for each chunk, walk objects by header-derived size
      marked: clear mark bit, live += size
      unmarked: type = kObjFree, arity = size,
                push into freeLists[size]
  reset bytesSinceGc
  gcThreshold = max(1 MiB, live * 2)
```

- mark bit 使用 `type` 最高位；只在目标进程 GC 时短暂存在。
- 非移动：根槽和 SSA 指针不需要更新。
- 锁顺序：`heap -> mailbox`。
  - 发送者复制消息时同时持有目标 heap 锁和 mailbox 锁，保证消息在
    可见前不会被 GC 回收。
  - GC 同样先 heap 后 mailbox，不存在反向顺序。
- 其他进程仍可运行；GC 只暂停目标进程。

### 4.6 GC 触发

- 有根函数 prologue：`eir_gc_point()`（比较 `bytesSinceGc` 与阈值）。
- `receive` 入口。
- 显式 `garbage_collect/0`。
- 分配器本身**不触发** GC，因为构造中的 tuple/list/closure 可能尚未入根；
  由下一个安全点统一处理。

---

## 5. 调度器与 receive

### 5.1 进程

```cpp
struct Process {
  uint64_t id;
  atomic<int> state;      // Runnable/Running/Blocked/Done
  ucontext_t ctx;         // 1 MiB stack + guard page
  Heap heap;
  vector<RootFrame> roots;
  uint64_t gcThreshold, gcCount;
  mutex mailboxMu;
  deque<Value> mailbox;
  mutex runMu;            // 同一时刻只允许一个 worker 执行该进程
  jmp_buf jump;           // 进程异常边界
  //
  unordered_set<uint64_t> links;  // 受 g_linksMu 保护
  atomic<bool> trapExit;
  atomic<bool> pendingExit;
  Value pendingExitReason, exitReason;
};
```

### 5.2 runMu 握手

进程可能在 swap 前被 sender 唤醒并再次入队；如果另一个 worker 立刻执行
同一 ucontext，会出现同一进程双栈运行。

解决：

- worker 执行进程期间持有 `runMu`；
- 另一个 worker 即使取到同一进程，也会阻塞在 `runMu`；
- 原 worker 完成 `swapcontext` 后释放锁。

### 5.3 本地/全局队列

- 每个 scheduler 有本地 deferred deque，只被其 worker 线程访问。
- 被消息唤醒的进程优先进入当前 scheduler 本地队列。
- `spawn` 新进程进入全局队列，利用多核。
- 本地队列超过 64 项时溢出到全局队列。

### 5.4 抢占

每个函数入口 `eir_tick()`，每 10000 次调用让出。纯计算循环若没有函数调用
不会被抢占；这是当前限制。

### 5.5 选择性 receive

```llvm
define internal i32 @eir_recv_pred_N(i64 %msg, ptr %binds, ptr %outer)
```

运行时：

```text
loop:
  check pending exit
  gc_point
  snapshot = mailbox       (持锁拷贝)
  root snapshot slots
  for each snapshot msg:
     clause = predicate(msg, binds, outer)
     if clause > 0:
        check pending exit
        remove mailbox[i]  (索引稳定，append-only)
        pop snapshot roots
        return
  pop snapshot roots
  lock mailbox; if new messages: continue
  state = Blocked; unlock; yield
```

- 谓词执行时不持有 mailbox 锁。
- mailbox 快照在运行时根帧中，谓词内 GC 安全。
- 非移动 GC 保证快照中的旧指针仍有效；根帧保证对象不被 sweep。
- 匹配后按索引移除；只有接收者删除消息，所以索引稳定。

---

## 6. 退出、Link 与 Supervision

### 6.1 退出原因

```cpp
Value exitReason;        // normal / error / 用户 exit(Reason)
bool failed;             // 是否异常
bool terminationSet;     // eir_raise/eir_exit/pending 已设置
```

- 正常返回：`exitReason = normal`，`failed = false`。
- 运行时错误：`eir_raise()` 设置 `failed=true`，`exitReason = error`，
  并记录可读 crash 字符串用于日志。
- `exit(normal)`：正常退出。
- `exit(Other)`：异常退出，原因保留用户 term。

### 6.2 Link 集合

- 所有 `Process::links` 由全局 `g_linksMu` 保护。
- 锁顺序：`g_linksMu -> g_registryMu`。
- `spawn_link` 在子进程入队前原子建立双向 link。
- `link(Pid)` 在 `g_linksMu` 下检查目标状态，避免与目标退出竞争。
- `unlink(Pid)` 移除双向 link。
- 进程退出时：
  1. 在 `g_linksMu` 下取 peers 快照，从所有 peer 的 links 删除自己；
  2. 释放锁；
  3. 对每个 peer 传播退出信号。

### 6.3 退出信号传播

- `Reason == normal` 且目标非 trapping：忽略。
- 目标 trapping：发送 `{'EXIT', Pid, Reason}` 到 mailbox。
- 目标非 trapping 且异常：设置 `pendingExitReason` + `pendingExit`，
  如有必要唤醒目标；目标在下一个 `eir_tick` / `receive` 安全点检查并退出。
- 不跨线程 `longjmp`；退出信号由目标线程自己处理。
- 退出原因 Value 在目标堆中，GC 根包含 `pendingExitReason`。
- 目标因 link 退出后，会继续向它自己的 links 传播原因。

### 6.4 竞态处理

- `link` 与退出竞争：目标退出前在 `g_linksMu` 下完成 link 快照，或 link
  检查到 Done 后按 noproc 处理。
- `eir_spawn_link`：子进程先注册，再建立 link，最后入队。
- 目标正常返回前会再检查一次 pending exit，减少“最后一次函数返回后
  信号丢失”的窗口。
- 多个异常信号竞争时，pending 原因可能被覆盖；当前不保证严格顺序。

---

## 7. 崩溃模型

每个进程 trampoline：

```cpp
if (setjmp(p->jump) == 0) {
  run entry;
  checkPendingExit();
  failed = false; exitReason = normal;
} else if (!terminationSet) {
  failed = true; exitReason = error;
}
state = Done;
finishProcess(p);
swapcontext back;
```

- 主进程异常：打印原因，退出码 1。
- 普通进程异常：打印原因，其他进程继续。
- `longjmp` 跳过 C++ 析构与根帧清理；进程即将销毁，可接受。
- 不使用 C++ 异常穿过 `extern "C"` ABI。

---

## 8. 多模块与热替换

### 8.1 编译期

- 所有模块的 atom 统一编号。
- 函数符号带长度前缀和 hex 转义。
- 导出函数生成 ExternalLinkage 可写槽。
- 远程调用强制 export 检查。
- 生成内部 `eir_register_exports()`，在 `main` 中、`eir_boot` 前调用。

### 8.2 运行期

- `eir_register_export` 把 `(module, function, arity) -> slot` 存入全局表。
- `eir_hot_swap` 在锁内查找槽并执行 release atomic store。
- 远程调用 acquire atomic load；替换实现后，新调用立即走新代码。
- 已在旧实现中运行的进程继续执行旧代码（代码页未卸载）。
- 没有动态加载器/版本管理/旧代码回收；当前 API 用于验证接缝。

### 8.3 未完成

- 本地直接调用不走槽，所以热替换只影响远程调用。
- 新实现必须是已加载的代码地址；需要 ELF loader/JIT 才能真正部署。
- 需要模块版本、函数签名哈希、code_change 协议。

---

## 9. 性能

机器：9 核 ARM64，LLVM 18.1.3，Release。运行时间不含编译/链接。

| 程序 | 时间 |
|---|---|
| `fib(30)` | ~8 ms |
| `sum(1e6)` 尾递归 | ~3 ms |
| 20 万轮 ping-pong（40 万消息） | ~0.21 s |
| 8 进程并行 `fib(30)` | ~18 ms（1 调度器 ~56 ms） |

为什么 GC 没有毁掉数值性能：

- 纯整数函数通过效果分析跳过根帧/GC 点；
- 整数算术内联；
- 尾递归 `musttail`；
- 消息局部性调度；
- 只有分配/接收/未知调用函数支付 GC 安全点成本。

GC 成本集中在：

- 有大量临时值的函数（每个表达式结果一个根槽）；
- mark/sweep 遍历 live heap 与 chunk；
- free list 精确尺寸匹配，未做合并/分代。

---

## 10. 测试

`tests/run_tests.sh` 覆盖：

- 基本打印/tuple/list
- 函数子句、守卫、case
- 100 万次尾递归（musttail）
- spawn/send/receive/选择性 receive
- 重复变量模式、receive guard
- 闭包捕获/嵌套闭包/fun ref
- 浮点/整数混合算术
- 20 万轮 ping-pong、8 进程并行
- 子进程崩溃隔离
- GC：闭包、mailbox、guard 内 GC、100k 分配循环、显式 GC
- supervision：`spawn_link` + `trap_exit` + EXIT、正常退出、链式传播
- 多模块远程调用、未导出诊断
- main/1 参数

`ctest` 额外包含：

- `tests/hotswap_test.cpp`：导出槽注册 + 原子热替换 + 未知导出错误。

未来测试：

- GC 随机分配/强制 GC/根完整性 fuzz
- link/monitor 竞态模型检查
- 调度器状态机模型检查
- 多模块符号/槽稳定性 golden test
- GC 性能与内存高水位回归

---

## 11. 已知限制

1. GC 非移动、无压缩、无 free block 合并；高水位。
2. 纯算术浮点分配可能绕过静态效果分析；显式 GC 兜底。
3. 根帧生命周期到函数返回，临时值可能过度保留。
4. 61 位整数，无 bignum。
5. 无 binary/map、receive after、try/catch、if、列表推导、位语法。
6. link 原语级；无 monitor/kill/OTP supervisor。
7. 内部错误原因统一为 atom `error`，丢失 badarith/badmatch 细节。
8. 热替换仅远程调用；无动态加载器/卸载。
9. 无分布、无节点 id。
10. 动态类型，无 `-spec`。
11. Linux + ucontext；运行时不可移植到 Windows。
12. guard 纯度不强制；直接 `receive`、`=` 绑定、send、spawn/link/exit/
    process_flag/garbage_collect 会被编译拒绝，但用户函数间接副作用仍可能
    破坏谓词语义。
13. `-export` 仅约束远程调用。
14. 进程栈溢出触发 SIGSEGV，不是可捕获的进程级退出。

---

## 12. 下一阶段

1. bignum、binary、receive after
2. monitor / spawn_monitor / kill / OTP supervisor 风格库
3. GC 改进：free block 合并、分代、类型反馈去装箱、唯一所有权 move
4. 热更新加载器 + 模块版本 + code_change
5. 分布、进程注册表、追踪
6. 渐进类型与 statepoint GC

Eir 0.2 的核心命题已经成立：

> Erlang 的 Actor 语义、精确 GC、link/supervision 原语、多模块与
> 稳定函数槽，可以在 LLVM 原生代码上同时存在，而且纯数值热点
> 不需要为 GC 支付线性成本。
