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
| **融合乘加曾是错的，连带四个函数出错——已修复** | `FMSUB`/`FNMADD`/`FNMSUB` 的两个选择位映射错了，于是 `math.sumprod()` 的浮点结果符号相反、`log2()` 恒差 `0.0223674`、`pow()` 因此全错、`hypot()` 返回 `nan`。**判据来自编译器而不是手册**：`clang --target=aarch64-linux-gnu` 编出 `a*b+c`→`fmadd`、`-(a*b)+c`→`fmsub`、`-(a*b)-c`→`fnmadd`、`a*b-c`→`fnmsub`，写成位就是 `negate_product = bit15 XOR bit21`、`negate_addend = bit21`。**四条单指令检查 + 一条 25 条指令的链路检查固定了它**，`log2` 与 `pow` 也因此从差分套件的已知差异列表里移出 |
| **`datetime.datetime` 的前三个字段恒为零** | **分界正好在第四个参数**：`datetime(2021,7,15)` 全零、`datetime(2021,7,15,11,22,33)` 得到 `0000-00-00T11:22:33`、`datetime(9999,12,31,23,59,59)` 得到 `0000-00-00T23:59:59`——**前三个字段恒零，后三个正确**。CPython 的 `new_datetime_ex2` 前七个参数是 `int year, month, day, hour, minute, second, usecond`，在 `x0`–`x6`，**所以零的是 `x0`–`x2`、对的是 `x3`–`x5`**。

**3.12.13 的源码还给出一个不对称：`SET_YEAR` 是两次字节写（`data[0]`、`data[1]`），而 `SET_MONTH`/`SET_DAY` 是 `uint32` 里的**位域赋值**，编成 `bfi`。**`bfi w9,w2,#6,#6` 在 E2 里是对的**（一条单指令检查）。

**更关键的一条推理：如果 `year` 到达时真的是 0，`check_date_args` 会抛 `ValueError`（`year < MINYEAR`）——但它没抛。所以参数到达是好的，零化发生在**之后**。**

**而 `date`、`time`、`datetime` 三者的对照给出了最清楚的一张图：**

```
date.__reduce__()      b'\x07\xe5\x07\x0f'                     正确
time                   11 22 33                                 正确
datetime.__reduce__()  b'\x00\x00\x00\x00\x0b\x16!\x00\x00\x00'   只有前四个零
```


**六条构造路径全部失败，而 `date` 的每一条都正常：**

```
fromisoformat   前四零
strptime        全零
fromordinal     全零
combine         前四零
```

**所以不是某一条构造路径的问题——是它们共用的那一个函数，即 `new_datetime_ex2` 调用 `set_date_fields` 的那一处。**

**五路对照，只有一路错：**

```
date                    b'\x07\xe5\x07\x0f'                     正确
time  naive             b'\x0b\x16!\x00\x00\x00'                 正确
time  aware（带 tzinfo）  b'\x0b\x16!\x00\x00\x00'                 正确
datetime naive          b'\x00\x00\x00\x00\x0b\x16!\x00\x00\x00'   前四零
datetime aware          b'\x00\x00\x00\x00\x0b\x16!\x00\x00\x00'   前四零
```

**`time` 的 aware 版本和 naive 一样正确，所以不是 `hastzinfo` 那条路；`date` 的四个字节全对，而它用的是同一个 `set_date_fields`。只有 `datetime` 丢它那 10 个字节里的前 4 个。**

**往二进制里找过之后，`strb` 的偏移是 24、27、28、31、32、35**——与 `data` 在 25 一致（`hastzinfo` 占 24，`fold` 在 35）。**而 25、26 上没有 `strb`**，所以年份那两个字节**很可能被融合成了一次存储**。**两个裸探针排除了这条：未对齐的 `strw`/`strh` 在偏移 25 上两边一致；`type->tp_alloc` 那样的间接调用也一致。****所以「融合成未对齐存储」和「间接调用丢参数」都不是。**

**范围已经精确到四个字节。**`datetime(2021, 7, 15, 11, 22, 33, fold=1)` 与 `usecond=999999` 的对照：

```
fold         1                正确   偏移 35 之后
usecond      0f 42 3f         正确   偏移 32-34
hour/min/sec 0b 16 21         正确   偏移 29-31
year/month/day                零     偏移 25-28   ← 只有这四个
```

**只有偏移 25–28 失败，而那正好是 `data[0..3]`、正好是 `_PyDateTime_DATE_DATASIZE`。**而 `check_date_args` 没有抛异常，说明那时 `year >= 1`，**所以是 `tp_alloc` 那个调用之后 `year/month/day` 变成了零。**
**一个裸程序测过「跨函数指针调用后仍使用三个局部变量」，两边都对——所以不是调用把变量清了。**

**一个独立复刻的结论：**把 `Include/datetime.h` 的布局和 `set_date_fields` 按源码写成一个**裸 aarch64 程序**（无 libc，`svc` 直接写 stdout），在 E2 和 qemu 上跑，**两边输出完全相同**——`year=2021 month=7 day=15 hour=11`。**所以存储逻辑本身没问题，问题在 CPython 的分配路径或它特定的构建。**

**偏移我算错过一次，这里记正确的。**`_PyTZINFO_HEAD` 是 `PyObject_HEAD`(16) + `Py_hash_t hashcode`(8) + `char hastzinfo`(1)，**所以 `data` 在偏移 25**，不是我先按 `int hashcode` 算的 20。`data[0..3]` 是 25–28、`data[4..6]` 是 29–31。**在 25–31 上逐字节写七次，全部生效**——所以「某个偏移的存储失效」这条路也排除了，而**上一轮基于 20 的那个结论是错的，已被这一轮取代**。
**`date` 走的是同一个 `set_date_fields`，它是对的；`time` 的时、分、秒也是对的。所以丢的恰好是 `datetime` 那四个日期字节，而写它们的函数在别处已经被验证过。剩下的是对象本身——`tp_alloc` 返回的对象，或对象在写入之后被重新初始化。**
**而 `set_date_fields` 的整条链路——`hashcode = -1`、两次字节写、`lsr #8`、以及调用者用 `rev16` 拼回年份——在 E2 里给出正确的 `2021`。**所以存储也不是问题。**剩下的是这两者之间：`tp_alloc` 返回的对象，或对象在写入之后被重新初始化。**位置参数也一样。`datetime(2021,7,15,5,6,7)` 得到年 0、月 0、日 0，而时、分、秒正确；`datetime.date(2021,7,15)` **全对**。**已排除**：调用约定（四种形式）、`datetime.py` 包装（C 层 `__new__` 同样为零）、关键字解析器、参数是否到达（类型校验正常）、超过八个参数的调用（`snprintf` 十一个参数正确）、getter/repr（`__reduce__` 显示 `data[]` 前四字节为零）。`now()`、`strptime()`、`combine()`、`fromordinal()` 全部受影响。 |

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
