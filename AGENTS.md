# AGENTS.md —— 给 AI 编程助手的开发约定

> 本文件是写给 **AI 编程助手**（Claude Code / Cursor / Copilot / Codex 等）看的项目说明书。
> 你在为本仓库改代码前，请先读完本文件；人也可以读，但重点在"约束"。
>
> 目标读者是**谷仓 SDGOODS 开放平台的用户**：他们用 AI 辅助，在这块圆屏设备上做二次开发。
>
> **归属**：本工程是**谷仓共创计划**的基础工程，对应**谷仓 SDGOODS 开放平台**与
> **谷仓次元屏（谷仓电子徽章）**设备；上述名称与本基础代码的著作权及相关权利，
> 均归**深圳希德创新网络有限公司（SDGOODS）**所有。
> 改代码时**不要删掉文件头的版权 / Required Notice 声明** —— 那是许可生效条件（见第 8 节清单）。
>
> **联系**：官网 [https://sdgoods.ai](https://sdgoods.ai) · 邮箱 `karl@sdgoods.ai`（商业授权 / 报 bug / 合作统一走这个邮箱）。
> 固件里带着它们（开机串口横幅打印官网与邮箱；**关于页显示官网、不展示邮箱**，按产品口径），
> 宏是 `SDGOODS_HOMEPAGE` / `SDGOODS_CONTACT_EMAIL`，定义在 `main/gen_build_version.cmake`
> —— 不要在别处另写字面量。

---

## 0. 改代码前第一步：检查开发环境（必做）

**你（AI）在动任何代码之前，必须先确认用户的环境能编译这块固件。** 直接跑本仓库自带的检查脚本：

```bash
python3 tools/check_env.py            # 人类可读 + 分步进度；退出码 0=可编译，1=有必需项缺失
python3 tools/check_env.py --json     # 结构化输出（进度走 stderr，stdout 仍是纯 JSON）
```

逐条处理输出：
- `python3` / `ESP-IDF` / `esptool` 任何一个 `XX`（必失败）且退出码为 `1` → **停下，先帮用户把环境补齐**，
  不要凭「应该能编译」继续。ESP-IDF 报「已安装但未激活」时，先 `source <IDF>/export.sh` 再编译；
  ⚠️ **解包安装的 ESP-IDF（目录里没有 `.git`）用 `export.sh` 会静默失效**，此时改用它：
  `eval "$(python3 $IDF_PATH/tools/idf_tools.py export --format=key-value)"`。
- `node/npm` 报 `!!`（缺失）时：如果用户**要改/增中文文案**，先 `npm i lv_font_conv`，
  否则字体生成会失败、烧出满屏方框；若本次不碰中文文案可忽略。
- 完整工具清单、各系统安装步骤、串口驱动见 [`docs/ENVIRONMENT.md`](docs/ENVIRONMENT.md)。

> 这一步是「开发的基础」：环境不对，后面所有编译 / 烧录 / 截屏自测都没法进行。

---

## 0.2 长任务要给进度提示（AI 行为约定）

编译 / 烧录 / 检查环境 / 发布固件这类任务动辄几十秒到十几分钟。
**中间连续 30 秒没有任何输出，用户就会以为卡死**。所以：

**① 开场先报路线图**：`📋 本次共 N 步，预计 X 分钟`。

**② 每步开始、结束各播一条**，格式固定：

| 时机 | 格式 | 示例 |
|---|---|---|
| 开始 | `⏳ [k/N] <步骤> —— 预计 ~<时长>` | `⏳ [2/6] 编译固件 —— 增量约 50 秒，全新约 3–6 分钟` |
| 成功 | `✅ [k/N] <步骤> —— <关键结果>` | `✅ [2/6] 编译完成 —— 1,683,856 字节` |
| 失败 | `❌ [k/N] <步骤> —— <原因>；已停在 xx` | `❌ [4/6] 烧录失败 —— 端口被占用，未继续` |

常见场景的划分与预估（按需取用，编号不强制）：

| 场景 | 步骤 | 预估 |
|---|---|---|
| 检查环境 | 7 项逐项检查 | 3–10 秒（脚本自带 `[k/7]` 分步进度） |
| 装环境（国内） | 切镜像 → 拉 SDK → 下工具链 → 装 Python 依赖 → 放 LVGL 离线包 | 10–40 分钟（约 1.2 GB） |
| 编译 + 烧录 | 激活环境 → 编译 → 产物核对 → 烧录 → 等开机 → 验证 | 2–6 分钟 |
| 发布到平台 | 通道 → 编译 → 探测设备 → 能力检查 → 搜集信息 → 截图 → 打包校验 → 上传 | 3–8 分钟 |

**③ 超过 60 秒的步骤一律后台跑**，启动后立刻说一句「已开始，跑完我回报」。
⚠️ **不要把输出全 tail 掉**：编译至少要保留 `Project build complete` 与
`xxx.bin binary size ...` 这两行——它们是「真的编出来了」的硬证据。

**④ 三种常见「卡住」要主动说明**，别让用户干等：

- **编译停在下载**：首次构建会由组件管理器拉 LVGL（~98 MB，国内可能很慢）。
  可先解压 24 MB 离线包，见 [`docs/ENVIRONMENT.md`](docs/ENVIRONMENT.md) §6。
- **烧录停在 `Connecting...`**：端口常被浏览器里的 Web Serial / 串口监视页面占住
  （`Resource busy`）。请用户关掉那个页面，**不要** `kill` 浏览器。
- **configure 长时间无输出**：全新构建要删大量文件，可能撞上批量删除守卫。先说明在等守卫，再排查。

**⑤ 播报是单向输出，不算打断用户** —— 不得为了播报进度而改成向用户提问。
需要用户决策的提问次数仍按各流程自己的约定来（发布流程是「只在四处打断」）。

---

## 0.5 一句话说清项目

ESP32-S3 + 360×360 圆屏的桌面设备固件。ESP-IDF 5.5 + LVGL 8.3.11。
纯 C，没有第三方 UI 框架。

工程**刻意分成两层**，这是本仓库最重要的一条结构性约定：

```
components/sdgoods_board/     平台层（板级支持包）
    include/  对外接口（应用层唯一该 include 的地方：sdgoods_board.h）
    src/      实现：LVGL 移植、触摸、音频、应用框架、开机流程
    lcd/      ST77916 QSPI 面板驱动
    fonts/    中文子集字体（由 tools/gen_fonts.py 生成）

components/sdgoods_launcher/  平台层：多应用启动器 + 控制中心
    include/sdgoods_cc.h      控制中心 API（顶部下滑那个浮层）
    src/sdgoods_cc.c          控制中心实现（一级 3 键 + 设置二级页 4 键）
    include/                  launcher / app_sdk / device_mode / slot_cover

main/                         应用层
    main.c        装配点：初始化平台 + apps_register() 接线
    apps/         ★ 用户的应用写在这里
    patches/      对 LVGL 的补丁（自动应用）

platform/                    ★ 平台托管层（开发者勿改、勿提交改动）
    partitions.csv          多应用分区表（平台安装时用自己的官方版覆盖）
    prebuilt/               本地调试用的预编译引导层：
                                bootloader.bin / partition-table.bin

tools/                      开发 / 发布脚本
    new_app_project.py     派生独立应用工程（PLANE 形单应用直启 + **默认裁成最小体积固件**，见 §3 与 skill sdgoods-new-app）
    gen_fonts.py            生成中文子集字体（新增中文文案后必跑）
    pack_app.py             打包单应用固件（平台提审用）
    flash_local.sh          ★ 本地调试一键烧录（自动用 platform/prebuilt 引导层）
    screenshot_recv.py      串口截屏（真机自证用）
```

**改代码前先问自己：这是应用层的事，还是平台层的事？**
99% 的二次开发需求（加应用、改玩法、改界面）都只在 `main/apps/` 里做。

---

## 0.6 我要做 X → 读哪个文件（文档路由表）

找不到路时先看这张表，别全文搜索。**它与 `README.md` 里那张是同一份内容 ——
两边要一起改**（这里给 AI 用，README 给人和 AI 用）。

| 我要… | 先读 | 入口 / 关键文件 |
|---|---|---|
| 配环境、第一次编译烧录 | `docs/ENVIRONMENT.md` → `docs/BUILD.md` | `python3 tools/check_env.py` → `tools/build.sh` |
| **从零做一个自己的应用** | §3b 本节 + skill `sdgoods-new-app` | `python3 tools/new_app_project.py HelloApp`（不给名也行，默认生成 `HelloApp`；**默认已裁成最小体积**，要完整能力加 `--no-trim`） |
| 理解整体分层、运行时、钩子机制 | `docs/ARCHITECTURE.md` | `components/sdgoods_board/` ⇄ `main/` |
| 写应用界面（安全区 / 手势 / 文案 / 生命周期） | `docs/APP_SDK.md` + `include/sdgoods_ui.h` | `main/apps/ui_<name>.c` |
| **改顶部下滑菜单 / 控制中心** | `docs/ARCHITECTURE.md` §3.5 + `docs/APP_SDK.md` §3.2 | `components/sdgoods_launcher/src/sdgoods_cc.c` |
| 新增/改中文文案（否则屏上是方框） | §4 本节 + skill `sdgoods-fonts` | `python3 tools/gen_fonts.py --check` |
| 真机验证 / 截屏自查 | §7 本节 + skill `sdgoods-screenshot` | `python3 tools/screenshot_recv.py -p <串口> -t` |
| 存数据（掉电不丢） | `docs/APP_SDK.md` | `/appdata/<app_id>/` |
| 发布上架到开放平台 | `docs/PUBLISHING.md` + `docs/MCP_CONTRACT.md` | `tools/pack_app.py` → `sdgoods_publish.py mcp-upload` |
| 崩了 / 花屏 / 卡顿 / 内存不对 | `docs/ARCHITECTURE.md` + skill `sdgoods-crash-triage` | 串口日志 + 截屏 |
| 换板子 / 改引脚 | — | `components/sdgoods_board/include/board_pins.h` |
| 把整个仓库变成我自己的品牌固件 | `docs/STANDALONE_PROJECT.md` | `tools/new_standalone_project.py` |
| 多应用插槽 / 槽地址与封面布局 | `docs/MULTI_APP_DYNAMIC_SLOTS.md` | — |
| 许可范围 / 商标能不能用 | `LICENSING.md` / `TRADEMARK.md` | — |

---

## 1. 编译与烧录（照抄，不要自创命令）

```bash
# 编译（首次会自动下载 LVGL，并自动应用 main/patches 里的补丁）
idf.py set-target esp32s3     # 仅首次
idf.py build

# 烧录 + 看日志
idf.py -p <串口> flash monitor
```

⚠️ **有几个坑，务必按下面的方式做：**

1. **每次改完必须真编译**（`idf.py build`），不要凭"看起来对"就说改完了。
   `-Werror=all` 是开着的，警告会直接变成错误。
2. **如果用户的工作副本是「编辑目录 / 构建目录分离」的**，改了源码要先同步到构建目录再编译
   —— 具体路径问用户，不要猜。同步时**整个 `components/` 也要一起同步**（不只是 `main/`），
   而且同步完 `find . -name "*.c" -exec touch {} \;` 强制重编，否则可能烧出新旧混合体。
3. **不要 `rm -rf build`**。要么让 ninja 增量编译，要么换一个新的 `-B build_xxx` 目录。
4. 串口号会变（S3 原生 USB-Serial-JTAG 的编号与芯片 MAC 绑定），**不要把串口写死**，
   先 `ls /dev/cu.usbmodem*` 或 `ls /dev/ttyACM*` 看当前是什么。
   烧录前若报 `Resource busy`，用 `lsof /dev/cu.usbmodemXXXX` 查是谁占着
   （常见：浏览器打开了 Web Serial 页面，关掉即可）。
5. **不要改 `managed_components/`**。它是组件管理器下载的，会被重新覆盖；
   要改 LVGL 就改 `main/patches/` 下的补丁文件（见第 6 节）。
6. **不要改 `platform/` 下的引导层**。它包含 `partitions.csv`（分区表）与
   `prebuilt/bootloader.bin`、`prebuilt/partition-table.bin`（平台官方预编译引导层）。
   平台安装固件时会用自己的官方引导层覆盖这些内容，本地调试用的预编译件也由仓库维护者
   用平台构建产物同步，**开发者改了也不会生效、还可能让分区表与平台不一致导致 OTA 失败**。
   本地自测烧录用 `python3 tools/flash_local.sh`，它会自动烧入 `platform/prebuilt/` 的引导层。

---

## 2. 两层边界：什么能改，什么不能改

### 硬约束

- **平台层不能 `#include` 应用层的头文件**（如 `ui_home.h`、`ui_flappy.h`）。
  平台层需要"回主页""有新应用要轮询"这类信息时，走注册接口 —— 见下一小节。
  反过来（应用 `#include "sdgoods_board.h"`）是正常且推荐的。
- **新增应用必须注册**。只写了 `ui_my_app.c` 而不改 `apps_registry.c`，表现是
  「编译通过、但启动台没有按钮、poll 也不被调用」。在本仓库内加演示应用时手动加进 s_apps[]；要独立开发自己的应用请用 `new_app_project.py` 派生（见 §3）。
- **不要动 `components/sdgoods_board/` 里的这些**（调过参数、有实测依据）：
  - `src/sdgoods_lvgl.c` 的绘制缓冲配置（内部 SRAM 双缓冲 8 行 + 异步 flush；
    改回 PSRAM 或调大 queue 会出黑条/红线）
  - `lcd/sdgoods_lcd.c` 的 vendor 初始化序列与 SPI 队列深度/分片大小
  - `src/sdgoods_audio.c` 的 I2S 与功放启停时序（关功放有 64ms 淡出防爆音）
- 🔴 **引脚：这 8 个脚不准分配给任何应用 / 业务逻辑 —— `0 / 3 / 19 / 20 / 43 / 44 / 45 / 46`。**
  它们分别是启动 strap（0 / 3 / 45 / 46）、USB D−/D+（19 / 20）、UART0 下载口（43 / 44）。
  最狠的是 **45**：复位瞬间被拉高会把 SPI flash 供电切到 1.8V，ROM 连二级引导层都装不进来，
  **整机全黑且没有任何串口** —— 这是全表唯一确定性变砖的脚。其次是 **19 / 20**：S3 的 USB
  PHY 只能走这两个脚、没有备选，固件一配就当场断线且复位回不来（客户报「识别不出串口」
  先查这两个，再查 0）。
  ⚠️ **这类违规在设备跑起来之后没有任何异常表现，只在刷机 / 复位那一瞬间发作** ——
  别信「编译能过、跑起来也正常就没事」。**两道闸都走：**
  · 写 `GPIO_NUM_45` 这类**宏名** ⇒ `board_pins.h` 用 `__attribute__((error(...)))` 让
    `idf.py build` 当场失败，**报错里直接印中文原因**。看到这个报错不要改 `board_pins.h`
    去绕过（那等于拆防线），要换脚或向用户说明做不了。
  · 写 `#define X_GPIO 45` / `1ULL << 19` / `gpio_set_level(45,…)` 这类**数字** ⇒ 编译器
    拦不住，必须跑 `python3 tools/check_reserved_pins.py`，退出码 `0` 才算过。
  **完整理由与形式是 `components/sdgoods_board/include/board_pins.h` 顶部的「保留引脚清单」
  与「编译期拦截」两段，两处口径不一致时以那边为准。** 想加一个 GPIO 前先去那个文件查占用：
  这块板子上其实只剩 `1 / 8 / 14 / 39` 四个脚是空的，而它们一个都没引出来。
  ✅ 静态检查脚本还会**校验 `board_pins.h` 里的清单还在**（防止有人把清单删掉就没人拦了）；
  派生工程 / AI 生成的代码可以 `--root <目录>` 扫。
- **许可：本仓库统一 Apache-2.0**（这是对外的法律承诺，不是注释）：

  | 目录 | 许可 | 能不能改 |
  |---|---|---|
  | `components/sdgoods_board/` | Apache-2.0 | ✅ 可商用，保留声明即可 |
  | `main/`（应用层） | Apache-2.0 | ✅ 可商用，保留声明即可 |
  | `main/patches/` | MIT | ❌ **不可改** —— LVGL 衍生，我们无权追加限制 |
  | `components/sdgoods_board/fonts/` | SIL OFL 1.1 | ❌ **不可改** —— Noto Sans SC 衍生 |

- **新建 `.c` / `.h` / `.py` 必须带许可头**。写完之后跑一次：

  ```bash
  python3 tools/add_license_headers.py --apply   # 幂等，已带声明的会跳过
  ```

  漏了不会编译报错，但一个新文件没有任何声明 = 许可不明，
  会让认真读许可的人不敢用（这跟"能不能编译"是两件事）。
  `main/patches/` 与 `fonts/` 会被脚本刻意跳过，那是正确的。

### 平台层需要回调应用层时：注册制

平台层不知道主页长什么样、有哪些应用。它只认 `sdgoods_hooks.h` 里这几个函数指针，
由 `main/apps/apps_registry.c` 填上，`main.c` 调 `apps_register()` 生效：

```c
sdgoods_apps_set_poll(fn);          /* 平台主循环每轮调用 → 汇总各应用的 *_poll() */
sdgoods_ui_set_nav(&nav);           /* nav = { home_create_show, home_show, apps_show } */
```

`sdgoods_lvgl_loop()` 里的 `sdgoods_apps_poll()` 就是这条链路。
**你不需要改平台层就为了让新应用跑起来** —— 往 `apps_registry.c` 的 `s_apps[]` 表里加一行即可。

### 新增 BSP 基础能力（能力登记表 + SDGOODS-CAPS 串口查询）

截屏（`'s'`）是第一个被做成「可选 BSP 基础能力」的功能，模式值得照搬：

- `components/sdgoods_board/include/sdgoods_caps.h` + `src/sdgoods_caps.c`：位掩码能力表
  `SDGOODS_CAP_*`，首位是 `SDGOODS_CAP_SCREENSHOT`；提供 `sdgoods_caps_add/has/names`。
  某能力初始化时调用 `sdgoods_caps_add(...)` 把自己登记进去。
- `components/sdgoods_board/src/sdgoods_console.c`：**常驻串口控制台**（始终编译，不依赖某能力是否编入），
  轮询 USB-Serial-JTAG：收到 `?` 回一行 `SDGOODS-CAPS:SHOT,...`（多能力逗号分隔，未启用任何可选能力则为空串）；
  收到 `s`/`S` 仅当 `sdgoods_caps_has(SDGOODS_CAP_SCREENSHOT)` 才触发截屏。
- 网页端「从设备截图」（谷仓开放平台 `upload-firmware.html`）先发 `?` 解析能力行：
  有 `SHOT` 才截图；**无 `SHOT`（含两次重试仍无响应）就弹窗提示用户去 BSP 启用该能力并重新烧录**，
  绝不盲发命令（旧/不兼容固件盲截会回颜色错乱的图）。

**新增任何 BSP 基础能力（BLE 配对、Wi-Fi 配网…）都走这套**：登记 `sdgoods_caps` + 让控制台应答 `?`。
这样网页/AI 端能自动探测能力、缺失时给明确指引，而不是静默失败。PC 端可用
`tools/screenshot_recv.py --caps -p /dev/cu.usbmodemXXXX` 验证设备能力。

---

## 3. 加一个新应用

有两种场景，别混：

### 3a. 在本仓库（参考固件）里再加一个演示应用
手动三步（原 `tools/new_app.py` 已移除）：

1. 复制 `main/apps/app_template.c/.h` → `main/apps/ui_my_app.c/.h`，替换应用名与按钮文字；
2. 在 `main/CMakeLists.txt` 的 `SRCS` 里加一行 `"apps/ui_my_app.c"`；
3. 在 `main/apps/apps_registry.c` 加 `#include` 与 `s_apps[]` 表项。

### 3b. 从零开发你自己的应用并上架（推荐路径）
**不要**在本仓库里加 —— 用 `tools/new_app_project.py` 派生一个独立工程（PLANE 形单应用直启，
开机直接进你的 app，无启动台/演示），再从 `main/apps/ui_<name>.c` 改起。详见 skill `sdgoods-new-app`。

命令与命名：

```bash
python3 tools/new_app_project.py HelloApp            # 指定工程名（必须 ASCII，无 SDGOODS_ 前缀）
python3 tools/new_app_project.py                     # 连名字都不给也行 ⇒ 默认 HelloApp
python3 tools/new_app_project.py SNAKE --name-zh 贪吃蛇 # 中文名只进 app_meta.json，不进设备 UI
python3 tools/new_app_project.py HelloApp --no-trim  # 要完整能力（Wi-Fi/BLE + 中文界面）
```

⚠️ **派生工程默认是「最小体积固件」**：已删掉蓝牙 BLE、Wi-Fi 与中文字库，界面固定英文，**保留控制中心**。
同一空应用实测 **1,680,768 B（`--no-trim`）→ 662,944 B（默认）**，3 MB 槽位占用 53% → 22%。
代价是**没有中文字库** ⇒ 界面写中文会显示成方框（tofu）；要用中文请加 `--no-trim` 重新派生
（或按 skill `sdgoods-fonts` 恢复字库）。

新应用要接的框架（`app_template.c` 里已写好）：

```c
sdgoods_app_shell_bind(s_scr);                 /* 1. 顶部下滑出控制中心（设置 / 关于 / 关机或退出） */
sdgoods_app_shell_set_exit_cb(on_menu_exit);   /* 2. 退出清理：回调名别叫 on_exit！ */
sdgoods_app_shell_set_pause_cb(on_pause);      /* 3. 菜单打开/关闭时会调（可省） */
sdgoods_app_shell_set_resume_cb(on_resume);
lv_scr_load(s_scr);                       /* bind 要在 load 之后 */
```

**⚠️ `on_exit` 是 libc 里的函数**，用这个名字会直接编译失败
（`conflicting types for 'on_exit'`）。用 `on_menu_exit` 之类的名字。

**LVGL 是单线程的**：所有 LVGL API 只能在 LVGL 主循环
（`components/sdgoods_board/src/sdgoods_lvgl.c` 的 `sdgoods_lvgl_loop()`）里调用。
其它任务（BLE 回调、音频、串口）只能改标志位，由 `lv_timer` 或页面自己的 `*_poll()` 消费。

**`*_poll()` 的两条纪律**：

- 不在前台就立刻 `return`（否则白白占用每 2ms 一轮的主循环）；
- 内部**绝不做阻塞操作**（`vTaskDelay` / 等信号量 / 阻塞读串口）。
  需要等待的逻辑放到独立 FreeRTOS 任务里，poll 里只读标志位。

参考实现：`main/apps/app_template.c`（最小完整例子，无界面入口但一直参与编译，
所以模板不会失效）、`ui_flappy.c`（小鸟游戏 demo，带游戏循环）、`ui_home.c`（主页启动台，含控制中心集成，较复杂）。

---

## 3.5 应用级接口速查（写 app 必看：圆屏安全区 / 手势 / 一键构建）

下面三个是 AI 给这块圆屏写应用时**最高频**要用到的接口，集中在平台层头文件，
`#include "sdgoods_board.h"`（或对应的 `sdgoods_ui.h` / `sdgoods_gesture.h`）即可拿到。

### 3.5.1 圆屏安全区（`sdgoods_ui.h`）

这块屏是 **360×360 的圆形**，四角会被圆边切掉。**所有非全屏控件 / 文字 / 图片都应落在
安全矩形内**，否则被圆边裁掉一块：

```c
#include "sdgoods_ui.h"
/* 安全矩形：x,y ∈ [SDG_UI_SAFE_X, SDG_UI_SAFE_X+SDG_UI_SAFE_W) 同理 y。 */
#define SDG_UI_SAFE_X 60  #define SDG_UI_SAFE_Y 60
#define SDG_UI_SAFE_W 240 #define SDG_UI_SAFE_H 240
#define SDG_UI_RADIUS  180 #define SDG_UI_CX 180 #define SDG_UI_CY 180

if (!sdgoods_ui_in_safe_area(x, y)) { /* 这个点在圆边外，会被裁掉 */ }
if (sdgoods_ui_in_circle(x, y))      { /* 点在圆内 */ }
```

> 这些是几何参考值；不同批次屏可见半径略有差异，**改完务必用截屏核验**（见第 7 节）。
> 全屏背景 / 圆形遮罩才允许超出安全区贴住圆边。按钮栅格常量 `SDG_UI_BTN1_X…SDG_UI_BTN6_*`
> 已经在本安全区内，直接用即可。

### 3.5.2 应用手势（`sdgoods_gesture.h`）

设备级导航（顶部下滑出控制中心、上滑回主页）由 `sdgoods_app_shell_bind(scr)` **自动接管**，
不要重复绑。app 只想加自己的手势时，用这一层薄封装（内部复用平台打磨过的成熟原语，
**不新写手势检测**，因此不会重蹈 LVGL 接管 / 误触的坑）：

```c
static sdgoods_tap_ctx_t s_tap_ctx;          /* 必须是静态存储，生命周期覆盖整屏 */
static void on_back(void)   { /* 左滑返回 */ }
static void on_tap(void *ud){ (void)ud; /* 点按（带位移守卫，滑动掠过不算点按） */ }

void ui_myapp_show(void) {
    s_scr = lv_obj_create(NULL);
    /* ... 画界面 ... */
    lv_scr_load(s_scr);
    sdgoods_app_shell_bind(s_scr);           /* 设备级导航：必须先 bind */
    sdgoods_app_on_gesture(s_scr, SDGOODS_GESTURE_BACK, on_back);  /* 左滑返回 */
    sdgoods_app_on_tap(s_scr, &s_tap_ctx, on_tap, NULL);          /* 点按屏幕任意处 */
}
```

- 手势类型目前支持 `SDGOODS_GESTURE_UP`（底部上滑）/ `SDGOODS_GESTURE_BACK`（左滑到右）。
- **点按务必走 `sdgoods_app_on_tap` / `sdgoods_tap_bind`**，不要 `lv_obj_add_event_cb(..., LV_EVENT_CLICKED, ...)`
  直接绑——那会绕过位移守卫（按下滑走再松手也触发，误触）。
- 更细的设备级手势策略（PRESS_LOCK 所有权、点按位移守卫）见 `sdgoods_tap.h` 顶部长注释。

### 3.5.3 一键构建 / 烧录（`tools/build.sh`）

封装了「env 坑」（关闭三个沙箱变量、保留 `CODEBUDDY_SESSION_ID`、自动 `source` IDF export），
AI 或开发者一行就能构建，不用记 export / unset：

```bash
python3 tools/check_env.py          # 照例先查环境
tools/build.sh                      # 原地构建到 build_pub
tools/build.sh flash                # 构建 + 烧录（引导层用 platform/prebuilt 预编译件）
tools/build.sh dev                  # 构建 + 烧录 + 打开串口监视
tools/build.sh -B build_fixNN       # 指定构建目录（换名字即可，不要 rm -rf 旧目录）
```

- 烧录用 `platform/prebuilt/` 的官方引导层（bootloader@0x0、partition-table@0x8000），
  **不要改 `platform/`**（见第 6 条）。等价手写见 `tools/flash_local.sh`。
- 想看底层手动命令（含 env unset 三连）见 `sdgoods-ai/skills/sdgoods-build-flash/SKILL.md`。

---

### 3.6 派生独立工程（做成你自己的产品，而非在参考固件里加 app）

如果你要的不是「在本仓库加一个 app」，而是「**把仓库复制成你自己的独立固件工程**」
（独立命名、开机直入你的 app、独立 git，但仍保留手势 / 控制中心 / 开发边界），
**不要**按 §3 改——另行照 [`docs/STANDALONE_PROJECT.md`](docs/STANDALONE_PROJECT.md) 走完整 Step 1–8。

关键提醒（AI 常踩）：独立工程**自动拥有控制中心**，它来自 `components/sdgoods_launcher`
（`sdgoods_cc.c`），只要你 `sdgoods_app_shell_bind(scr)` 且 `main/CMakeLists.txt` 的
`REQUIRES` 里留着 `sdgoods_launcher`，顶部下滑就会弹出（一级页 3 个键：设置 / 关于 / 关机或退出），
**无需自己实现**。删掉 `components/sdgoods_launcher` 才会丢控制中心。

> 控制中心的**完整 API 与一级/二级页布局**见 [`docs/APP_SDK.md §3.2`](docs/APP_SDK.md)。
> **SINGLE（单应用）模式下，控制中心第 5 个键是 `Power`（关机）；MULTI（被启动器管理）模式下才是 `Exit`（返回启动器）**——
> 这是平台按本固件是否「被启动器管理」自动切换的，app 不用管。想感知「控制中心是否盖在我上面」（如游戏暂停），
> 复用外壳的 `set_pause_cb` / `set_resume_cb` 即可。

> 🛠️ **自动化（普通用户上平台首选）**：「复制仓库 → 改名 → 瘦注册表 → 删 demo → 替换硬编码」已封装进
> `tools/new_standalone_project.py`，一条命令即可生成独立工程（详见 `docs/STANDALONE_PROJECT.md` 顶部）。
> 手动改时务必注意下文「改名坑」——全仓约 35 处 `SDGOODS_EBADGE` 写死在工具/文档里，
> 漏改会导致烧录/打包去找不存在的文件。

---

## 4. 改了中文文案 → 必须重新生成字体（最容易忘的一步）

中文用的是**子集字体**（只包含源码里扫描到的字），所以新增任何汉字后不重新生成，
屏幕上就是**方框（tofu）**：

```bash
python3 tools/fetch_fonts.py     # 首次需要：下载 OFL 源字体到 tools/fonts/（不入库）
npm i lv_font_conv               # 首次需要：装字体转换工具
python3 tools/gen_fonts.py --bin ./node_modules/.bin/lv_font_conv
python3 tools/gen_fonts.py --check        # 只校验当前字体是否缺字（很快）
```

脚本会扫描 `main/` 与 `components/sdgoods_board/` 下的全部 `.c/.h`，重新生成
`components/sdgoods_board/fonts/` 下的 4 个字体文件，并逐字校验（缺字直接报错退出）：

| 文件 | 内容 | 用途 |
|---|---|---|
| `cn_font_14/16.c` | 扫到的**全部**字符 | 兜底（fallback），必须一个不缺 |
| `si_yuan_black_icon_14/16.c` | UI 精选子集（`tools/gen_fonts.py` 里的 `ICON_SYMBOLS`） | 主字体，缺字自动回退到 `cn_font_*` |

> 生成的字体文件头部带 **SIL OFL 1.1** 的版权声明（字形来自 Noto Sans SC），
> 这是许可要求，**不要删**。换字体用 `--font <路径>`，并确认对方的再分发授权。
>
> ⚠️ 注释里的中文**也会**被计入字符集（全量扫描，宁可多不可漏）。
> 所以写了很多中文注释后重新生成字体，体积会略增 —— 这是有意的取舍：
> 漏一个字就是屏幕上一个方框，几 KB 体积不算什么。

### 换字体 / 加长文案后：量一下宽度

改了字体文件或把某条文案改长了，**先离线量宽度再烧板子**（烧一次一分钟，量一次一秒）：

```bash
python3 tools/font_metrics.py                       # 内置的本项目关键文案表
python3 tools/font_metrics.py --strings "谷仓共创计划,按电源键返回"
```

它从生成的字体里解析 `glyph_dsc`（前进宽度，1/16 px）与 `cmaps`，算出渲染宽度，
标出**缺字**与**超宽**，并跟仓库首个提交的旧字体对比。

⚠️ 两个必须知道的点：

1. **圆屏的可用宽度不是常数。** 屏幕是圆的，同一行文字越靠上/下越窄：
   `可用宽度 ≈ 2*sqrt(180² - dy²)`（dy = 该行离屏幕中心的最远距离）。
   屏幕中心能放满 360px，而关于页 y=232 那行只剩约 **322px**（y 越大越窄）。
   所以文案表给每行都带 **y 坐标**，工具按弦宽自动收紧上限 ——
   只按"整行 340px"判，会在这种位置给出假 OK，而屏幕上是**两端被圆边切掉**。
   圆按钮上的文字不受弦宽限制（按钮自己是圆，按直径 76px 判）。
2. **太长就折行，别硬塞一行。** 限宽 + 居中 + `LV_LABEL_LONG_WRAP`：

   ```c
   lv_obj_set_width(lbl, 200);
   lv_obj_set_height(lbl, LV_SIZE_CONTENT);
   lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
   lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
   ```

   文案表里这种条目要在 `wrap` 字段写折行宽度，工具会**模拟折行后逐行判宽**
   （关于页的英文许可标签就是被这条抓出来的：单行 327px，折成两行后最宽 171px）。

注意设备端串口只有 `'s'` 截屏命令、**没有导航命令**，而且单张 360×360 截屏走
USB-Serial-JTAG 要约 **33 秒**，所以"手势到不了的界面"（启动台、菜单、关于）
在烧板子之前只能靠这个工具确认。
验证 UI 时如需自动走遍界面，可临时加一个"串口数字键 -> 切页"的探针
（见 `docs/ARCHITECTURE.md` §6 末尾的做法），**验证完必须删掉**。

---

## 5. 内存：这块芯片最容易踩的坑

- **内部 SRAM 很小**（约 400KB 可用），**PSRAM 有 8MB**。
- 大缓冲（GIF canvas、大图片、大数组）必须走 PSRAM：
  `heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)`。
- **但 LVGL 的绘制缓冲不能放 PSRAM**（QSPI DMA 弹跳缓冲预算极小 → 黑条 / 红线）。
  这块已经调好，别动 `sdgoods_lvgl.c` 里的缓冲配置。
- AI 常见错误：一次性创建几百个 LVGL 对象 / 大数组开在栈上 →
  运行时报 `NO_MEM` 或直接重启。加功能时优先"复用对象 + 固定大小数组"。
- 圆屏布局：可用区域比矩形屏小，四角会被圆边切掉。用 `sdgoods_ui.h` 的 `SDG_UI_*`
  栅格常量（已避开），别自己算坐标。

---

## 6. 不要直接改 `managed_components/`

LVGL 的 GIF 解码器被本项目改过（canvas 走 PSRAM、RGB565、源数据拷进 RAM），
改动**横跨 3 个文件**（`gifdec.c` / `gifdec.h` / `lv_gif.c`），必须成套替换。

- 补丁文件在 `main/patches/lvgl-8.3.11-gif-psram/`，随源码提交；
- `main/CMakeLists.txt` 在 CMake configure 阶段自动调用
  `main/patches/apply_lvgl_patches.py` 覆盖过去，并**逐字节校验**；
- 只改一半的症状：`too few arguments to function 'gd_open_gif_data'` 编译失败，
  或开机动画颜色发花。

要升级 LVGL 版本，见 `main/patches/README.md` 的升级步骤。

---


## 7. 改完 UI 怎么自己验证（强烈建议）

设备支持**串口一键截屏**，这是 AI 自证 UI 改动的最有效手段 —— 别只靠读代码：

```bash
python3 tools/screenshot_recv.py -p <串口> -o /tmp/shot.png -n 1 -t
# -t: 每 5 秒重发一次触发，收到就停
```

设备侧触发方式：**向串口发 `s`**（菜单里已没有截屏按钮；脚本加 `-t` 会自动发）。

然后**打开 PNG 看一眼**（AI 可以直接看图）：中文有没有方框、控件有没有重叠、
颜色对不对、有没有被圆边切掉。这一步比读十遍代码有用。

游戏类改动可以用 `tools/plane_stat.py` 边玩边统计道具掉落/档位/受击次数。

---

## 8. 提交前检查清单

- [ ] `idf.py build` 真的过了（不是"应该能过"）
- [ ] 新应用已注册进 `apps_registry.c`（启动台有按钮 + poll 被调用）
- [ ] 新增中文字符已重跑 `tools/gen_fonts.py`，且 `--check` 零缺字
- [ ] 文案改长/字号改大后跑过 `tools/font_metrics.py`，**圆屏上的整行文本没超弦宽**
      （长文案要像关于页那样限宽折行，别硬塞一行；该行 y 坐标变了要同步改文案表）
- [ ] 没有在平台层 `#include` 应用层的头文件（分层没被破坏）
- [ ] 没有把大数组/大缓冲放到栈上或内部 SRAM
- [ ] 回调名没有撞 libc（`on_exit` / `on_read` / `on_write` 等）
- [ ] `board_pins.h`、`sdgoods_lvgl.c` 的缓冲配置没被顺手改掉
- [ ] **没碰保留引脚**（`0 / 3 / 19 / 20 / 43 / 44 / 45 / 46`）：
      `python3 tools/check_reserved_pins.py` 退出码为 `0`
      （非 0 时看输出：`1` = 真占用了 / 或清单被删；`2` = 一个文件都没扫到，结论不可信）
- [ ] 新建的 `.c` / `.h` / `.py` 都带了许可头（`python3 tools/add_license_headers.py`）
- [ ] 提交平台的是**不带地址**的应用包（`python3 tools/pack_app.py` 校验通过），
      不是 `merge_bin` 生成的合并镜像（后者会让用户设备刷完无法启动）
      —— 引导层（bootloader / 分区表 / 启动器）由官方发布，开发者账号传这类包平台会 **403** 拒绝
- [ ] 改过 `platform/partitions.csv` 的话：平台「默认文件」里那份分区表也重新上传了
      （两边是同一套布局的两个副本，任一不同步 → 用户刷完起不来；平台会校验应用分区的落点）
- [ ] 没有删掉已有文件头的版权 / `Required Notice` 声明（删掉即失去使用授权）
- [ ] 没动 `main/patches/` 与 `fonts/` 的许可声明（这两处的许可由上游决定，不可更改）
- [ ] 截屏验证过画面（UI 类改动）；临时探针 / 调试代码**已全部删干净**
- [ ] 新增界面文案都用了 `SDG_T("中文", "English")`（不要只写中文）
- [ ] 按钮回调用的是**语言无关的键**，不是按钮文字（改了文字回调会失效）
- [ ] 品牌名、公司名、联系邮箱都从 `build_version.h` 的宏取，没有另写一份字面量
- [ ] 文档里的文件树 / 文件名与真实目录一致（平台层文件都带 `sdgoods_` 前缀）

---

## 9. 把固件提交到谷仓 SDGOODS 开放平台（AI 也能做）

开发完、本地截屏自测通过后，把固件交到 **谷仓 SDGOODS 开放平台**（广场）。完整说明在
[`docs/PUBLISHING.md`](docs/PUBLISHING.md)，REST 端点 / 字段表 / 两条 MCP 通道的区别见
[`docs/MCP_CONTRACT.md`](docs/MCP_CONTRACT.md)，这里给 AI 最短路径。

> ⚠️ **先定通道（两条，鉴权互斥，别混用）**：
> - **MCP 开发者令牌（`sdg_` 开头）—— 生产默认、AI 直推首选**。令牌在平台「个人中心 → 开发者令牌」生成。
> - **网页手动** —— 人类自己上 [sdgoods.ai](https://sdgoods.ai) 传包填表，AI 不代推。
> - **生产环境默认没有邮箱登录态**，`login`/`publish`（邮箱验证码 REST）只是内部联调参考，**不是对外发布通道**。
> - 令牌失效时（`-32001`）**向用户重新索取 `sdg_` 令牌**，绝不用邮箱 REST 绕过。

### 推荐：MCP 令牌直推（`sdg_`，AI / CI 一键）

```bash
# 1) 保存开发者令牌（只需一次；或临时 export SDGOODS_DEV_TOKEN="sdg_..."）
python3 tools/sdgoods_publish.py set-token "sdg_你的令牌"

# 2) 校验并导出「不带地址」的应用包（必做，本地先挡掉 merged.bin/bootloader/分区表）
python3 tools/pack_app.py      # → dist/<项目名>_app.bin（附 .json 元数据）

# 3) 直推（status 默认提审中，过审即上架）
python3 tools/sdgoods_publish.py mcp-upload \
  --file dist/<项目名>_app.bin --name "我的固件" --category game \
  --desc-zh "中文简介" --desc-en "English intro" --shots shot1.png shot2.png
```

重新发布先 `mcp-replace <旧id>`（下架→删除）再 `mcp-upload`；下架 `mcp-unpublish`、删除 `mcp-delete`、
列出自己的 `mcp-firmwares`、防砖校验 `mcp-download <id> --check-sha256 <本地sha256>`。
全部子命令见 `python3 tools/sdgoods_publish.py --help`。

> 直接调接口的**内部参考**（邮箱验证码 `login` → presign 直传 → `POST /api/firmwares`）见 `docs/PUBLISHING.md` 文末「附」，仅供平台联调 / 自定义客户端，**不用于对外发布**。服务端字段名是 `descZh` / `descEn`（不是 `desc`），`category` 必须是平台已有分类 slug（先 `GET /api/categories` 核对）。

