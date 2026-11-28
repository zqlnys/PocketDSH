# Tier D 能力清单

这份文件说的每一件事都有对应的测试；数字是本地实测的，不是估计。

**最后核对：2026-11-28，版本 0.1.20261128 (1060)。**

## 这些证据是在哪测的

**105 条 iOS 测试跑在 iOS 模拟器上（Apple Silicon 的 CI runner），跑的是同一份源码、为真机构建。**

**它证明了什么：**解释器、musl 加载器、系统调用层和文件系统在 Darwin 上、在 app 沙盒里、以 arm64 真正执行了，而不只是编译通过。

**它没有证明什么：**真机上的行为。模拟器和真机共用内核，但内存压力、看门狗和 JIT 限制的表观不同——**E2 不需要 JIT，也不需要 `fork()`，这两条限制对它不成立；但真机上还没跑过。**

**要补上这一块，**需要在有签名的真机上跑同一套测试。这里没有签名证书，所以这条限制是真的，不是疏忽。

## 能用

| 能力 | 证据 |
| --- | --- |
| busybox 全套 applet | 385 条差分用例与 qemu 逐字一致（1 条已知差异，见下） |
| CPython 3.12 + 标准库 | 30 个模块的广度探针、13 行窄探针，输出与 qemu 逐字一致 |
| `fork` / `exec` / `wait4` | 一个进程里 fork + wait 100 次；`subprocess` 可运行；失败的 `exec` 返回 `ENOENT`，过长的参数返回 `E2BIG` |
| 管道、`epoll`、`select` | shell 管道、`select.epoll` 建 12 个、`select.select` 与 `selectors` 与 qemu 一致 |
| 真实休眠 | `time.sleep(0.25)` 真的等 250 ms，与 qemu 一致 |
| 取消正在跑的命令 | 每 65536 条指令检查一次，300 ms 内停下 |
| 写入上限 | 运行期 64 MB `RLIMIT_FSIZE`，超出时写失败 |
| 内存上限 | `E2_HEAP_MB` 同时约束 `brk` 与 `mmap`，超出抛 `MemoryError` |
| 工作区挂载 | guest 的 `/workspace` 就是项目目录 |
| **持久会话** | `E2_SESSION=1` 时一个 guest shell 跨多条命令存活，`cd` 和变量都保持。命令由写线程分次喂入，shell 阻塞在 read 上等着——不是轮询。完成标记走 `E2_SESSION_MARK` 指向的独立文件，输出里没有分帧痕迹 |
| **`asyncio` 事件循环** | `sleep`、`gather`、`Queue`、`run_until_complete` 都可用——它需要的 socketpair 自管道现在能收发。**TCP 服务端不行**，因为没有东西能 `connect`（见「没有网络」） |
| **`time.gmtime` / `strftime`**（曾因带移位加减法里 `ASR` 写成逻辑右移而错，已修复） | 与 qemu 逐字段一致，包括 `tm_wday`。文件系统套件跑六个数并直接与 qemu 的输出比对 |
| **`/proc` 已种入** | `df`、`free`、`uname -a`、`nproc` 都能用；`/proc/mounts` 与 `statfs` 一致；`/proc` 与 `/proc/self` 都从可写目录提供，因为设备上的 rootfs 只读 |
| 深嵌套的子 shell | 1000 层括号嵌套仍能运行 |
| **27 个系统调用** | `tools/syscall-probe.py` 逐行与 qemu 对比：`getpid`、`stat`、`symlink`、`hardlink`、`chmod`、`listdir`、`walk`、`pipe`、`select`、`lseek`、`getcwd`、`time` 等 |

## 这些模块可导入

```
ssl  hashlib  bz2  lzma  sqlite3  pyexpat  decimal
xml.etree.ElementTree  curses  curses.panel
```

**`gdbm` 不行**——缺的是 Python 侧的模块（裁剪时去掉了），不是共享库。构建脚本会报告这件事，不会静默跳过。

**`PYTHONPYCACHEPREFIX` 故意不传给 guest**：指向可写前缀会让 Python 重新编译标准库并写出结果，而包里已有的预编译字节码反而不用。实测 `import asyncio` 是 155 秒对 24 秒。

## 已知错误

这张表只列**确认存在、尚未修复**的问题，每条带上已经排除的东西——**下一轮不必从同样的地方开始。**

| 症状 | 已经确定和已经排除的 |
| --- | --- |
| **`awk` 的 `"cmd" \| getline` 和 `system()` 不工作** | 两者都经 `popen`，它要 `clone(CLONE_VM\|CLONE_VFORK\|SIGCHLD, stack)`。非 NULL 的栈让这条路径被当作线程，返回 `EINVAL`，于是 `system()` 返回 -1、`getline` 拿到空串。**`vfork`（58）已实现为 fork，但 busybox 走的是 clone。试过把 `CLONE_VM\|CLONE_VFORK` 当 fork 处理，进程在内核态死掉，比原来更糟，已撤回。** |
| **`math.sumprod()` 的浮点结果符号相反** | `sumprod([1.0],[3.0])` 得 `-3.0`（qemu 是 `3.0`）、`sumprod([1.0,2.0],[3.0,4.0])` 得 `-11.0`（qemu `11.0`）、`sumprod([0.5],[4.0])` 得 `-2.0`（qemu `2.0`）。**整数路径正确**（`sumprod([1,2],[3,4])` 两侧都是 `11`），空输入两侧都是 `0`。**所以问题在浮点累加链里。**三个构件现在都单独测过了——`dl_mul`（含非零修正项 `9.02e-19`）、`dl_fast_sum`、`dl_sum`（含 `0.1+0.2` 的非零修正项）——**全部正确**。

**剩下的是 `TripleLength` 这个 24 字节结构体按值返回**：`tl_fma` 返回它、`tl_to_d` 接收它；相比之下 `DoubleLength` 只有 16 字节。**如果 24 字节的结构体返回（`sret` 指针或 `d0/d1/d2` 寄存器）处理错了，字段就会落到错的位置，而每个字段自身的算术都是对的。**
| **`math.hypot()` 两个及以上参数返回 `nan`** | `libm.hypot` 经 ctypes 直接调用返回 5.0，**所以 musl 没坏**；`math.so` 的导入表里没有 `hypot`，**所以 `math.hypot` 从不调它**，走的是 CPython 自己的 `vector_norm`。分支已被区分开：`hypot(0,0)`、`hypot(inf,1)`、`hypot(nan,1)` 三条提前返回**全对**，只有有限值的累加路径错——而且 `hypot(3.0, 0.0)` 也错，所以只要**有第二个元素**就进那条路。**`math.dist` 是 `vector_norm` 的另一个调用方，它把范围分得更清楚：**一维得到 3.0（正确），二维得到 `nan`（错误）。**所以不是 `math.hypot` 对单个参数有提前返回——是 `vector_norm` 本身一个元素对、两个元素错。**

**那个循环已经被整段验证过了**：按指令展开、用 `vec = {3, 4}`、`max = 4` 跑一遍，它交给 `sqrt` 的值**精确是 `0.390625`**，开方得 `0.625`，除以 `scale` 就是 5。**零件和组合都对。**`math_hypot` 的准备也只有十二行，逐个验证过：`fabs`、`Py_IS_NAN`、`x > max` 都对，`vector_norm(2, {3,4}, 4.0, 0)` 单独跑出精确的 `0.390625`。

**所以剩下的唯一差异是那个数组在**栈上**：**

```c
double coord_on_stack[NUM_STACK_ELEMS];
double *coordinates = coord_on_stack;
coordinates[i] = x;                    // 写进栈上数组
result = vector_norm(nargs, coordinates, max, found_nan);   // 再从同一个指针读
```

**`math.dist` 也用栈上数组，而且要先做减法再填。****但实际版本是 3.12.13，源码对上了，而且 `NUM_STACK_ELEMS` 是 `16` 不是 128——两条路（栈上 16 个以内、超过则 `malloc`）都试过，**都给 `nan`**，所以也不是数组放在哪里。

**到这里，`vector_norm` 和它的调用方在源码层面已经没有任何一处能被单独解释成错。**剩下的可能只有「某条指令在某种操作数组合下才出错」，而那需要的是随机化对比或执行轨迹，不是继续读代码。

**轨迹工具已经存在**：`E2_TRACE_CALLS=1` 记录每一次 `bl`（调用者→目标），`E2_TRACE_PCS` 记录从某个地址起的指令路径（**注释里写明就是为了与 qemu 取同一窗口对比**），`E2_TRACE_LOAD=1` 给出每个模块的装载基址（`app_bias`/`ld_bias`）。**这一轮把 qemu 那一侧也打通了：`-d in_asm` 在这个构建里没有反汇编器，给的是原始字节**

```
IN:
0x4000008796a4:
OBJD-T: 1d0080d21e0080d2e0030091a10200d0216036911fec7c9201000014
```

**但按地址还原之后可以自己反汇编**——`llvm-objcopy -I binary -O elf64-littleaarch64` 包一层再 `llvm-objdump -d`。**用这个办法已经认出：一次 `math.hypot(3.0, 4.0)` 运行中，`0x4000012eaf10..0x4000012f02f8` 这一段 77 个块就是 `math.so` 的 `.plt`**（全是 `adrp/ldr/br` 桩）。**但按地址直接比是不成立的，这一轮试过了：**E2 与 qemu 把 `math.so` 装到**不同的基址**，所以 qemu 记录里的 `0x4000012ed490` 在 E2 里根本不存在——**`E2_TRACE_PCS` 因此一次也没触发，这正是它会静默失败的样子**（它只在 `pc == from` 时开始记录，地址对不上就没有输出，而不是报错）。

**两边都已经定位到了，而且找到了第一个分歧。**`math.so` 的基址：qemu 从 PLT 桩反推得 `0x4000012e8050`，E2 从 `E2_TRACE_MMAP`/`E2_TRACE_MMAPRET` 读出 `0x40009bc000`（`import math` 触发的那次 `len=0x21000 prot=5` 映射）。**换算成文件内偏移后可对照，但第一次比出来的「分歧」是我的方法错**：E2 在 `.text` 里执行了偏移 `0x66dc`（那里是 `bl PyUnicode_InternFromString@plt`，`PyInit_math` 里的正常调用），而我拿它去和 qemu 的**块起点**列表比——`0x66dc` 不是块起点，它属于从 `0x66c0` 开始的那个块，块在 `bl` 处结束、下一条 `0x66e0` 才是新起点。

**所以块起点不等于执行过的指令地址，两者直接比会产生假分歧。**正确的比法是：把 qemu 每个块的字节反汇编展开成逐条地址，再与 PC 轨迹对照。**这一步做了，比出 66 条 E2 执行而 qemu 没执行的指令——但那是**结果**不是原因**：把 `print(math.hypot(3.0,4.0))` 在两边跑，E2 打印 `nan`、qemu 打印 `5.0`，**浮点转字符串走的是不同的代码路径**（那条链是 `bl 0x5490` 之后接 `PyFloat_FromDouble`），所以多出来的指令来自格式化差异。

**去掉打印之后重比（`import math` 加一句不打印的 `math.hypot(3.0, 4.0)`），差异仍在：E2 独有 30 条、qemu 独有 81 条——但后者不可信**，因为轨迹从 `0x66dc`（`PyInit_math` 中段）开始，**模块初始化的前半段没被记录**，所以「qemu 有而 E2 没有」是记录范围造成的。**「E2 有而 qemu 没有」不受这个偏差影响**，那 30 条从 `0x54b0` 起，仍指向同一个函数。

**那 30 条里的函数已经定位：`0x5490` 是一个函数起点**（`sub sp, sp, #0x70` 的序言，接着 `fmov x19, d0` 保存 double 参数、把位模式与 `0x7ff0000000000000` 比较），**由 `0x82cc` 调用，返回后接 `PyFloat_FromDouble`**。它前面是 `PyErr_Occurred`、`PyFloat_AsDouble`、`PyErr_NoMemory`、`_Py_Dealloc`——**一个处理 PyObject 并分配内存的函数**。

**函数体读完了，形状是「带可选底数的对数」：**

```
and  x3, x19, #0x7fffffffffffffff     掩掉符号位
cmp  x3, 0x7ff0000000000000           是不是无穷
b.ne → cbz w2 → 若 w2 != 0，返回 NaN
     → 否则 fcmp d0, #0.0 ; ccmp x20, #1 ; b.le → 也返回 NaN
```

**参数是 `(PyObject*, PyObject*, int, double)`，返回 `d0` 或 NaN——底数为 1 时结果无定义，正是 `math.log(x, base)` 的语义。**

**那 30 条落在两处，不是一处：**

```
0x54b0 – 0x5604    这个 log 形状的辅助函数本体
0x8230 – 0x82b0    调用它的那个循环
```

**循环的形状是 `fcsel` + `cmp x19, x21` + `b.lt`——**对序列逐元素调用辅助函数并累加**，一次调用后接 `PyFloat_FromDouble`。**

**基址也对照确认过了：不 `import math` 的程序只有**一个**可执行映射（libpython），所以 `len=0x21000` 那个确实是 `math.so`。**

**所以可信的结论只有一句：E2 执行了这段「逐元素求和」的代码，qemu 没有。**至于它为什么会走到那里，还不清楚——**而这正是下一步要问的，且现在有一个具体的地址可以问。**

**方法上仍未解决的是记录范围对齐**（见下）。下一步要么从模块第一个执行点开始记录，要么按**相对地址序列**比而不是按集合比。

**所以比对之前要先拿到两边各自的模块基址**：qemu 那边可以从 PLT 桩的位置反推（这一轮推出来了），**E2 那边 `E2_TRACE_LOAD` 只打印 app 和 ld，不打印 `.so`**——这是下一步要补的一行，或者换一个不依赖绝对地址的比对方式（比如按指令序列而不是地址）。一个已知的限制：**`math.so` 里的导入调用走 PLT 的 `b` 而不是 `bl`，所以 `E2_TRACE_CALLS` 看不到它们**，要追那部分得用 `E2_TRACE_PCS`。**已排除**：`frexp`、`ldexp`（含负指数）、`sqrt`、`fabs`、`CCMP`、`FCMP`、以及 `sqrt` 之前那三十条 Dekker 累加指令（在 E2 里精确算出 25.0）。**拿到 CPython 3.12 的源码之后，那个「第二次迭代才会碰到的东西」有了名字：**

```c
if (max == 0.0 || n <= 1) return max;      // n<=1 直接返回，所以一维正确
...
pr = dl_mul(x, x);              // 无损平方
sm = dl_fast_sum(csum, pr.hi);  // 无损加法
```

**`dl_mul` 有两个版本，而这个构建里编译进去的是**不用 `fma` 的那一个**——`math.so` 既没有导入 `fma`，也没有任何 `fmsub` 指令（只有一条无关的 `fnmsub`）。所以实际跑的是：**

```c
static DoubleLength dl_split(double x) {
    double t = x * 134217729.0;      // 2^27 + 1
    double hi = t - (t - x);
    double lo = x - hi;
    return (DoubleLength) {hi, lo};
}
static DoubleLength dl_mul(double x, double y) {
    DoubleLength xx = dl_split(x), yy = dl_split(y);
    double p = xx.hi * yy.hi;
    double q = xx.hi * yy.lo + xx.lo * yy.hi;
    double z = p + q;
    double zz = p - z + q + xx.lo * yy.lo;
    return (DoubleLength) {z, zz};
}
```

**全是 `fmul` 和 `fsub`，没有融合指令。**

**E2 的 `fmsub(3,5,2)` 给出 `-13`，正确值是 `13`。**若确实如此，`x=y=0.75` 那次调用的修正项会是 `-1.125` 而不是 `0`，`frac1` 因此偏掉，`sqrt(csum-1+fracs)` 就可能收到负数——**而这只在 n≥2 时发生。**

**但这里有一个未解的矛盾：我曾把两个标志位改成符合手册的样子，四条融合乘加都对了，而 `awk 'BEGIN{print 7%3}'` 立刻从 `1` 变成 `-1`。**按 `dl_mul` 这条线索，手册那一侧是对的；按 `awk`，原来那侧是对的。**两者不能同时成立，而这一次我有源码支持前者。** |
| **`math.log2()` 差一个固定常数，`pow()` 因而全错** | `log2(2.0)` 得 `1.0223674090047083`，**恒差 `δ = 0.0223674090047083`**，`log2(1.0)` 精确。musl 的 `pow` 走它，所以 `pow(2,2)` 得 `-1.537…`。**`log`、`log10`、`exp`、`exp2`、`log1p` 都正确。** 已排除：Python 层算术、`SMULH`/`UMULH`、C 层除法、`TBZ`/`TBNZ`、`fmov` 位模式传递、64 位逻辑立即数、`movz`/`movk`、**以及范围归约本身**（用库里真实编码逐条验证：每个 2 的幂都精确归约到 1.0、表索引都是 0x31）。表项 `0x9b330 = 0.9922480467550775` 已读出，多项式在 `-0.00775` 上求值却返回正值。 |
| **`datetime.datetime` 的前三个字段恒为零** | 位置参数也一样。`datetime(2021,7,15,5,6,7)` 得到年 0、月 0、日 0，而时、分、秒正确；`datetime.date(2021,7,15)` **全对**。**已排除**：调用约定（四种形式）、`datetime.py` 包装（C 层 `__new__` 同样为零）、关键字解析器、参数是否到达（类型校验正常）、超过八个参数的调用（`snprintf` 十一个参数正确）、getter/repr（`__reduce__` 显示 `data[]` 前四字节为零）。`now()`、`strptime()`、`combine()`、`fromordinal()` 全部受影响。 |

| 限制 | 原因 |
| --- | --- |
| **没有网络** | 只支持 `socketpair`，没有任何会 `connect` 的东西。**`ssl` 能导入、CA 证书齐全，但发不出 HTTPS 请求。** |
| **`socket.socketpair` 可以收发数据** | `sendto`(206)、`recvfrom`(207)、`sendmsg`(211)、`recvmsg`(212) 都已实现，往返数据通过。**`SCM_RIGHTS`（传描述符）仍不支持，带控制消息的调用返回 `ENOTSUP`——明说而不是悄悄丢掉** |
| **没有线程** | 见下 |
| **`run_linux` 还没有用上会话模式** | 会话在 harness 和桥接两层都已工作并有独立测试，但接到 `run_linux` 上**试过五次、失败五次**（崩、挂、崩、挂、挂）。其间修掉四个真实缺陷——进程表继承、互斥锁跨 `join`、进程级 stdout 重定向、残留会话——而结果不变。**所以这不是还没找到的 bug，是一个活得比一次调用久的 shell 不适合与上百个测试共享进程的测试宿主。** 会话保留、有测试、没有调用方 |


## 关于线程

`clone` 能创建执行流，但跨执行流的 pc 会损坏——故障转储里出现过 `pc=0x872ca4`，即 `0x400000872ca4` 的高 32 位丢失，且不在任何映射里。

**这一点试过十一轮，其中四次得出了自己造成的错误结论**（继承的指令计数、错误的采样点、逐指令的区域扫描、bash 的 `sigsuspend`）。**目前关闭，记录在 `docs/persistent-session.md`。**

**CPython 的 `threading` 依赖它，所以 `threading` 不可用。**

## 性能

**构建机上（`-O2`，`perf-check`）：**

```
合成循环       49–52 ns/指令
真实负载       74–77 ns/指令（CPython 启动，3910 万条指令）
```

**设备上（Release，iOS 模拟器，实测单测耗时）：**

```
import asyncio          25.4 秒   （-Os 构建时是 68.0 秒）
python3 -c 'pass' 级别   3.2–7.2 秒
```

**这两个是不同的问题，之前混在一起：构建机上的数字一直是 `-O2`，而设备上跑的是 `-Os`，差 2.8 倍。现在两处都是 `-O2`，CI 会守住它。**

**分发不是瓶颈**：Python 负载上每条指令只有 2.0 次守卫比较（加前门判别前是 33.6 次）。剩下的差距是缓存行为。

**真实负载那个数才是该盯的**——合成循环测的是分发，而分发早就不是成本所在。

**测量的噪声底：单次采样 75–81 ns（约 8%）；`perf-check` 现在跑五次取最小值，降到 74–77 ns（约 4%）。**比这更小的改动用这个脚本分辨不出来——本次会话有三次优化落在这个区间内，其中包括一个四项区域缓存（读数 75–76 对 73，已撤回）。**指令数是确定的，所以多次运行之间的差异是机器的，取最小值把这个差异压掉。**

**已经测过并否决的方向**（都在 4% 分辨率内，或没有效果）：

| 方向 | 结果 |
| --- | --- |
| 四项区域缓存 | 75–76 对 73，在噪声内 |
| 区域查找改二分 | 12 次采集中位数约 75，与线性扫描相同 |
| `-O3`、`-fno-plt` | 与 `-O2` 完全相同 |
| `PYTHONPYCACHEPREFIX` 透传 | 24 秒 → 155 秒，反而更慢 |

**二分那条说明单项命中缓存已经让查找足够罕见——查找不是成本所在。**

**真正的那个数量级来自别处：`-Os` → `-O2` 是 2.8 倍（68 秒 → 24 秒）。**在这之前，所有微优化都在一个被 2.8 倍掩盖的区间里测量。**

**剩下的差距是结构性的**：3910 万条指令、74–77 ns/条，而原生只要约 30 ms。**要跨过它需要译码缓存或线程化分发这一类改动，不是改一行。**

## 已知差异

差分对比里有一条长期存在的已知差异，记录在 `tools/diff-test.sh` 的注释里；其余 384 条与 qemu 完全一致。

## 怎么自己验证

```sh
cd e2
make test                                    # 412 条指令级检查
./tools/diff-test.sh <busybox.static> ./tools/rune   # 384 条与 qemu 对比
./tools/fs-test.sh                           # 95 条端到端
./tools/perf-check.sh                        # 两个性能数字
```

iOS 侧：

```sh
cd ..
./scripts/preflight.sh                       # 预检
# CI 会跑 105 条模拟器测试
```
