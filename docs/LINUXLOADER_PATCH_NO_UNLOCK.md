# LinuxLoader 免解锁补丁方案（patch-no-unlock）归档

- 状态：**已归档**（2026-12-05）。当前采用 **5 条**（基础 3 + AVB 2）；只写 2 条的
  收缩版列为**待实验**（见 2.1），尚未构建/刷入。
- 目标：RedMagic 12（NX819J，SM8975），RPMB 保持 locked，不做官方解锁
- 实现：`driver/src/targets/redmagic_sm8975.rs`，feature `patch-no-unlock`
- 选择方式：`targets/redmagic-sm8975/target.json` → `driver.patch_variants: ["patch-no-unlock"]`

## 1. 对象与指纹

| 项 | 值 |
|---|---|
| 文件 | stock `LinuxLoader.efi`（`_work/rm12_linuxloader_exact.efi`） |
| 大小 | 679,936 字节（0xA6000） |
| SHA-256 | `2b3a5f599bb9585d9301c1a144c2ac2637b513fda3986cb93b8ed80130a9a232` |
| 格式 | PE32+ AArch64，ImageBase 0，`.text` 0x1000–0x68000，RVA == 文件偏移 |

驱动在改任何字节之前，先逐条比对全部 5 个代码补丁点的原指令；**任一不符即整份不打**，
不会出现"补了一半"的外来镜像。

## 2. 当前采用：5 条（基础 3 + AVB 2）；只写 2 条列为待实验

两条启动路径的 AVB 校验都经过同一个包装函数 `sub_22164`：

| 调用点 | 所在函数 | 用途 |
|---|---|---|
| `0x14484` | `sub_13D90` | 正常启动（system/vendor 等 slot 校验） |
| `0xD9FC` | `sub_763C` | 第二启动路径（qtvm_dtbo 校验） |

因此只改包装函数内部即可同时覆盖两条路径、且与锁态无关：

| RVA | 原指令 | 新指令 | 作用 |
|---|---|---|---|
| `0x223AC` | `and w25, w26, #1`（`12000359`） | `mov w25, #1`（`52800039`） | 强制 allow-verification-error；校验失败也继续填 slot data |
| `0x2234C` | `mov w0, w22`（`2A1603E0`） | `mov w0, #0`（`52800000`） | `AvbSlotVerify` 恒返回 OK |

包装函数内部依据（已按汇编逐段核验）：

- `0x223AC` 的 `w26` 来自 `is_unlocked` 提取，`w25` 即传给 `sub_230C8` 的 allow 标志；
- `0x223F0/0x223F4` 以 `w3=flags`、`w4=allow` 调 `sub_230C8`；
- `0x22420` 的 allow 位跳过提前错误退出，`0x22428–0x22444` 的掩码 `0x39` 容忍
  `OK(0)/ERROR_VERIFICATION(3)/ERROR_ROLLBACK_INDEX(4)/ERROR_PUBLIC_KEY_REJECTED(5)`；
- `0x2234C` 是包装函数的最终返回。

**为什么不需要改调用方**：locked 调用方原本只接受结果 0
（`0x14580 cbz w22,0x145F8`、`0xDA64 cbz w25,0xDAA8`）。包装函数恒返回 0 后，
locked/unlocked 两个分支都走成功路径，所以 `0x144A4/0x14580/0xDA1C/0xDA64/0xDAE8`
这些调用方放行补丁全部不再需要。

### 2.1 待实验：只写 2 条（收缩掉基础 3 条）

- **状态：未实现、未构建、未刷入。** 当前归档与产物采用第 3 节的 5 条改法。
- 依据（stock 反汇编复核）：locked 状态下 `0x7500` 起的流程在 `0x7520` 读
  `is_unlocked`（`[0x76E5D]`），为 0 时 `cbz` 直接跳 `0x75B8`，跳过
  `0x7538/0x7580` 两次 QR 调用和 `0x75B4` 的回锁判断（`0x7600`）。因此基础 3 条
  对 `patch-no-unlock` 功能上多余。
- 若实验：把基础 3 点改为只校验不写入（保留原版指纹），或整组移除；运行时日志
  将从 `patched=5` 变为 `patched=2`。
- 风险边界：收缩版只在 RPMB 保持 locked 时安全。若设备日后被解锁（配置 A 场景），
  QR/回锁保护不存在，不能使用此收缩版。

## 3. 完整补丁集（代码 5 处 + 数据 1 处）

### 基础集（始终生效，与变体无关）

| RVA | 原指令 | 新指令 | 作用 |
|---|---|---|---|
| `0x34430` | `paciasp`（`D503233F`） | `mov w0, #1`（`52800020`） | QRCodeAuthenticationPassed 恒真 |
| `0x34434` | `str d8,[sp,#-0x70]!`（`FC190FE8`） | `ret`（`D65F03C0`） | 同上，函数体短路 |
| `0x75B4` | `cbz w8, 0x7600`（`34000268`） | `nop`（`D503201F`） | 回锁分支（`SetUnlockValue(0,0)`）永不进入 |

基础集防的是 root check 把 RPMB 写回 locked，与 AVB 无关，因此在两套配置里都保留。

> 2026-12-05 复核（按 stock 反汇编）：locked 状态下这段代码根本不会执行。
> `0x7500` 起的流程在 `0x7520` 读 `is_unlocked`（`[0x76E5D]`），为 0 时直接 `cbz` 跳到
> `0x75B8`，跳过 `0x7538/0x7580` 两次 QR 调用和 `0x75B4` 的回锁判断（`0x7600`）。
> 因此对 `patch-no-unlock` 而言基础 3 条功能上确实多余；它们目前保留，只是因为
> 基础集与 `patch-fake-relock` 共用，且额外充当原版指纹。若要求"只写 2 条"，
> 可把这 3 点改为只校验不写入。

### 变体集（`patch-no-unlock`）

即第 2 节的两条 `0x223AC` / `0x2234C`。

### 数据替换

| RVA | 大小 | 内容 |
|---|---|---|
| `0x6B288` | 219 字节 | 原厂解锁警告串 → 自定义文本（87 字节 + 零填充），纯外观，不影响逻辑 |

## 4. 已移除的补丁（留痕）

为达成"AVB 恒成功"曾加入、后经核验属于冗余并删除：

| RVA | 旧作用 | 删除原因 |
|---|---|---|
| `0x13DF8` | 正常启动 AVB flags 恒含 allow 位 | 包装函数 `0x223AC` 已强制 allow |
| `0xD398` | 第二路径 flags 4→5 | 同上 |
| `0x144A4` / `0x14580` | 放行 locked 调用方的结果检查 | 包装函数恒返回 0 |
| `0xDA1C` / `0xDA64` / `0xDAE8` | qtvm 路径放行 / 跳过元数据失败 | 同上；qtvm 专有处理已删除 |
| `0x150F8` | 强制 `verifiedbootstate=green` | 仅上报，改为"多余补丁"移除；需要绿态时可单条加回 |
| `0x13DDC/0x14060/0x14500/0x14550/0x14574/0x145B8/0x147D4` | 逐一钉死 boot-state 字段 | 已被证明不是启动失败点，属画蛇添足 |

历史背景：qtvm_dtbo 的失败（logfs 中 `invalid vbmeta header` →
`AuthQtvmDtboImg failed`）与随后的机型无法启动，最终判断为**分区表损坏**所致，
qtvm_dtbo 本身不是根因；相关补丁全部撤销。

## 5. 行为与边界

- RPMB 保持 locked，不写 RPMB、不改 keymaster；
- 容忍的是 AVB **校验类**错误（哈希/签名/回滚索引/公钥拒绝）；
- **硬错误**（OOM、IO 失败、vbmeta 头非法等）在产出 slot data 之前就失败时，
  调用方的空数据检查仍会拦截——这层无法也不应在此绕过，属于镜像/分区本身不可用；
- `verifiedbootstate` 绿色补丁已移除，容忍错误时可能上报 yellow(2) 而非 green(0)；
- 第二路径不再有 qtvm 专有处理，和主路径一样只依赖包装函数。

## 6. 构建与产物（2026-12-05）

```powershell
.\build.ps1 -Target redmagic-sm8975 -Profile full
```

Driver Features：`target-redmagic-sm8975,patch-no-unlock`；NVRAM Persist=0；签名启用。

| 产物 | 大小 | SHA-256 |
|---|---|---|
| `dist/redmagic-sm8975/full/BootMenu.efi` | 423,336 B | `E87385F5719E5E91283B5E1C34AFC8E2D6730DEEB7FD76C443D7F09EF9B3E6DD` |
| `dist/redmagic-sm8975/full/MemPatchDrv.efi` | 25,000 B | `9030547204FC5FBDB6DDF05C12AE906FA509B69408AAE242E232BFEA27BEB8FC` |
| `dist/redmagic-sm8975/full/qmcs-redmagic-sm8975-full.img` | 31,457,280 B | `312448B01B2AF7D97358BA590F6543C48550EA150B25B950BA1FF24E1E8D8F34` |

本次核验：

- 驱动补丁表中 5 个 `(RVA, 原指令, 新指令)` 条目全部存在；
- 变体名 `no-unlock` 存在，`fake-relock` 不存在；
- qmcs 镜像内 `BootMenu.efi` 与 `MemPatchDrv.efi` 与 dist 文件逐字节一致。

运行时确认：`\MEMPATCH.LOG` 出现
`[HIT LOAD] ... patched=5 variant=no-unlock ...` 即表示 5 处全部打上。

## 7. 与 patch-fake-relock（配置 A）的关系

两 feature 互斥（`compile_error!` 兜底）。配置 A 的前提是 keymaster TA 已把 RPMB
置为 unlocked，随后在三个上报点伪装 locked/green；本方案（配置 B）不碰 RPMB，
只让 AVB 恒成功。两者不可同时启用。

## 8. 附：特征匹配可行性（备选定位方式）

当前驱动用「固定 RVA + 原指令字」定位，最严格但绑定这一版 stock。若要做跨版本/
跨机型，可参考 `vendor/gbl_root_canoe/submodules/patcher` 的做法：带 `-1` 通配的
字节模式 + 指令解码 + 寄存器/栈数据流跟踪（`scan_gbl_patterns.py` 是同类扫描器）。

在 stock RM12 镜像（.text 0x1000–0x68000）上实测的语义特征：

| 特征 | 命中数 | 位置 |
|---|---|---|
| `and wA,wB,#1; cmp wB,#4; b.hs` | **1** | `0x223AC`（补丁点 A） |
| `mov w0,wN; add sp,sp,#0x2A0` | **1** | `0x2234C`（补丁点 B） |
| `add sp,sp,#0x2A0` | **1** | `0x22350`（该函数独有栈帧） |
| `mov w8,#1; mov w9,#0x39; lsl w8,w8,wN; tst w8,w9` | 3 | `0x144B8` / `0xDA30` / `0x22434`（包装 + 两调用方的内联 allow 处理） |

结论：这两处都能走特征匹配——A 点用三指令序列，B 点用函数独有的 `0x2A0` 栈帧
收尾；`0x39` 掩码链可作交叉验证但不能单独定位。实现时应要求「恰好命中一次 +
命中处原指令字校验」，任一不满足就放弃整份，避免误补。

跨镜像验证：工作区 Honor OTA 的 `uefi.img` 解包后（ELF → FV → LZMA，约 19 MB、
130 个 PE）对上述 `and/cmp/b.hs` 特征 **0 命中**，且全镜像没有
`vbmeta` / `AvbSlotVerify` / `ERROR_VERIFICATION` 字符串。说明这套签名不能直接
搬到 Honor；特征匹配仍属于逐镜像分析，定位到对方的校验函数后才能套用同样的
两指令改法。
