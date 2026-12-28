# DarkSword Lab

**Lab only.** Settings 里的「DarkSword · Lab」卡片会把一份 DarkSword 链打包装进 app，
用 `WKWebView` 加载。它只做 probe：验证内核读写，不做数据窃取。

## 前提

- **iOS 18.4 – 18.6.2（未修补）** 的 iPhone——这是这份泄露包里 RCE 偏移表覆盖的完整链窗口。
  18.7.x 只有路由标签，没有对应的 RCE 偏移表。
- 链里的 kernel 段（`src/libs/Driver/OffsetsTable.js`）有 XNU 23 / iOS 17 的偏移（含 17.7–17.7.2 的 build hack），
  但入口段 `rce_module.js` 的 per-build 表只有 18.4–18.6.2 的 6 个 build，所以 17.6.1 走不通整条链。
- 链的偏移表在 `Resources/darksword/rce_module.js`：138 个 (机型, build) 键，6 个 build
  （22E240 / 22E252 / 22F76 / 22G86 / 22G90 / 22G100），23 个机型家族（iPhone11,8 … iPhone17,5）。
  18.7 不在这张表里。
- 不需要 HTTPS / secure context；链只用相对 URL，`localHost` 由 `location.protocol + "//" + location.host` 拼出（自定义 scheme 下 `location.origin` 是 `"null"`）。

## 怎么工作

```
Settings → Open DarkSword lab
   → DarkSwordLabView (WKWebView)
   → WKURLSchemeHandler "darksword://" 从 Resources/darksword 读文件
   → darksword://lab/index.html
       index.html → frame.html → rce_loader.js
       → rce_worker_18.6.js  (18.6/18.6.1/18.6.2) 或 rce_worker_18.4.js (其它)
       → rce_module.js / rce_module_18.6.js
       → sbx0_main_18.4.js → sbx1_main.js → pe_main.js（probe 版）
```

用自定义 scheme 而不是本地 HTTP 服务器：不用开 socket、不用加 ATS 例外、不会有端口冲突。

## probe 做什么

`pe_main.js` 由 `src/main.js` 加 `PD_PROBE = true` 重新打包，`Chain.runPE()` 成功后立刻：

- `Chain.testKRW()` 读内核魔数 `0xfeedfacf`，输出 `krw=ok` / `FAIL`
- 打印 kernelBase / getpid / getuid
- `syslog(0, ...)` 与 `/private/var/tmp/darksword-probe.txt`
- 之后直接 return，跳过 TaskRop 注入 / sandbox token / keychain 等全部数据窃取模块

成功判据：设备日志或 `/private/var/tmp/darksword-probe.txt` 里出现 `krw=ok kernelBase=...`。

## 版本覆盖（对公开源码的核对）

| 区间 | 链 | 状态 |
|---|---|---|
| iOS 13.0 – 17.2.1 | Coruna | 公开有完整阶段代码（BlackGarden 分析），不在本 bundle 里 |
| 17.3 – 18.3 | — | 只有 kernel 段偏移（XNU 23/24 表），没有 RCE/沙盒段 |
| iOS 18.4 – 18.6.2 | DarkSword | 本 bundle，probe 版 |
| 18.6.3 – 18.7.2 | 仅路由标签 | 无对应 RCE 偏移表 |
| iOS 26.x | C10 / GhostWave | 静态审计结论：不能用于真机（偏移被扰乱、CVE 已修） |

公开路由（`lp-router.js`）写的就是：iOS 13–17 → Coruna，iOS 18 → DarkSword，iOS 19+ → C10。

## 没验证的

**这条链还没有在任何真实 iOS 设备上跑过。** 这里没有 iOS 设备，模拟器也不是 18.4–18.7 的
WebKit。已经从 `rce_loader.js` 与 worker 里逐个核对：所有 `getJS(...)` 请求的文件都在
`Resources/darksword/` 里（包括 18.4 路径需要的 `rce_worker_18.4.js`——原仓库只叫
`rce_worker.js`，这里复制了一份同名文件）。

## Coruna lab（iOS 13.0 – 17.2.1）

Settings 里另一个入口「Open Coruna lab」，加载 `Resources/coruna`（来自 BlackGarden 的
`coruna-kit/coruna-main`，README 称已改成可本地托管，作者在 15.4.1 / 16.5 / 17.0 上测过）。

- 入口 `coruna://lab/group.html`；按 `platformModule.platformState.iOSVersion` 选
  Stage1（jacurutu / bluebird / terrorbird / cassowary / buffout）
  → Stage2（breezy15 / breezy / seedbell 系列，含 PAC bypass）
  → Stage3_VariantA/B（Mach-O payload builder + 沙盒逃逸）
- Stage3 再从同 scheme 取 `payloads/manifest.json` 与 `payloads/<hash>/<file>`（20 个 hash 目录、91 个条目）
- 这是原始 kit，**没有做 probe 裁剪**；跑通后会继续进入它的 payload / post-exploit 流程
- 自定义 scheme handler 现在按实例带 `scheme` 字段：`darksword` 与 `coruna` 各一份

**仍未在真机上验证**（同 DarkSword：这里没有 iOS 设备）。
