/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 平台层（板级支持包 BSP）
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
 *   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于平台层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

#pragma once

#include <stdint.h>
#include "driver/gpio.h"

/*
 * ══════════════════════════════════════════════════════════════════════════════
 * 🔴 保留引脚清单 —— 本文件是唯一出处。禁止被任何应用 / 业务逻辑分配使用。
 * ══════════════════════════════════════════════════════════════════════════════
 *
 *   BOARD_RESERVED_PINS: 0 3 19 20 43 44 45 46      （供 grep / 静态检查检索）
 *
 * 为什么需要这张表：strap 引脚只在**复位那一瞬间**被 ROM 采样一次，之后就是普通
 * IO —— 这正是平台层自己敢拿 45 / 46 当屏数据线、拿 3 当功放使能的原因。所以危险
 * 从来不是"这个脚被用了"，而是下面两件事：
 *   ① 复位瞬间该脚被**外部电路**顶成 ROM 不接受的电平；
 *   ② 运行期该脚被固件改成 USB / UART 之外的东西（19 / 20 / 43 / 44 属此类）。
 *
 * ── A. 一碰就硬砖 ───────────────────────────────────────────────────────────
 *   45   VDD_SPI 电压选择。复位时低 = 3.3V（本板正确值）；被拉高 ⇒ 切 1.8V
 *        ⇒ 3.3V 的 flash 直接读不出 ⇒ ROM 连二级引导层都装不进来 ⇒ 全黑且无串口。
 *        这是全表唯一"确定性变砖"的脚，严重级别和 IO0 完全不是一回事。
 *
 * ── B. 一配就失去唯一数据口（复位也回不来）──────────────────────────────────
 *   19   USB D−
 *   20   USB D+
 *        ESP32-S3 的 USB PHY 只能走这两个脚，**没有备选管脚**（不像 UART 可换脚）。
 *        本机对外唯一接口就是它（USB-Serial-JTAG）。固件一旦 gpio_config 这两个脚，
 *        PHY 立刻失效 ⇒ 串口当场消失；下一轮启动还会再配一次 ⇒ 复位也救不回。
 *        客户报「识别不出串口」，先查 19 / 20，再查 0。
 *
 * ── C. 不一定马上砖，但会把救援路径堵死 ──────────────────────────────────────
 *   0    启动模式选择。复位时低 = 下载模式，高 = SPI Boot。
 *        ⚠️ 分寸要准：**单纯在固件里把 IO0 当普通 IO 用，多数情况不至于变砖**
 *        （复位后 GPIO 回高阻，ROM 读到内部上拉 = 正常启动）。真正出事是叠加了
 *        「外部电路在复位瞬间定住电平」（本机无外露排针，那只能是拆机飞线）或
 *        「固件本身在崩溃循环、USB 反复枚举不上、系统干脆看不到端口」。
 *        所以 IO0 是概率放大器，不是确定性杀手 —— 但它会把"救回来的手"减少一只。
 *   43   UART0 TXD —— ROM 的下载 / 日志串口（sdkconfig: CONFIG_ESP_CONSOLE_UART_DEFAULT）
 *   44   UART0 RXD —— 同上。这两个脚是 USB 彻底死掉之后**唯一还没死的救砖通道**
 *        （USB-TTL 接 43 / 44，再把 0 拉低）。被业务逻辑占用 = 最后一条后路也焊死。
 *        附带后果：启动日志会乱、走 UART 刷机时会话被干扰。
 *
 * ── D. 已被平台占用 / 影响很小，但因为是 strap 就一并不给 ────────────────────
 *   3    JTAG 源选择（strap）+ BOARD_AUDIO_PA_EN_GPIO（已被功放使能占用）
 *   46   ROM 日志开关（strap）。被拉高只是看不到 ROM banner，影响最小。
 *
 * ── 已占用的其余引脚：不是"禁用"，是"没有余量"──────────────────────────────
 *   屏 18 / 40 / 46 / 45 / 42 / 41 / 21 / 9 / 12 / 13、电池 7、I2C 10 / 11、
 *   触摸 4 / 5、电源键 6、MIC 16 / 2 / 17、SPK 48 / 38 / 47 / 15、功放 3。
 *   SPI Flash 固定占用 26–32；8MB **Octal** PSRAM 固定占用 33–37
 *   （sdkconfig: CONFIG_SPIRAM_MODE_OCT=y ⇒ 33–37 是 PSRAM 的 IO4–7 与 DQS）。
 *
 * ── 结论：整颗 S3 在这块板子上只剩 1 / 8 / 14 / 39 四个脚是空的 ──────────────
 *   （39 = MTCK；40 / 41 / 42 已被屏占用，所以 JTAG 事实上不可用。）
 *   而本机是 58mm、9mm 厚、**无外露排针**的设计 —— 所以"留给用户的引脚"实际为零。
 *   要加硬件能力，先改本文件并同平台方对齐；不要在应用层另起一套引脚常量。
 * ══════════════════════════════════════════════════════════════════════════════
 */

#define BOARD_LCD_SPI_IO_TE              18
#define BOARD_LCD_SPI_IO_SCK             40
#define BOARD_LCD_SPI_IO_DATA0           46
#define BOARD_LCD_SPI_IO_DATA1           45
#define BOARD_LCD_SPI_IO_DATA2           42
#define BOARD_LCD_SPI_IO_DATA3           41
#define BOARD_LCD_SPI_IO_CS              21
#define BOARD_LCD_GPIO_RST               9
#define BOARD_LCD_POW_EN_GPIO            12
#define BOARD_LCD_GPIO_BACKLIGHT         13
#define BOARD_LCD_BACKLIGHT_LEDC_INVERT  0
#define BOARD_LCD_RGB565_TX_BYTE_SWAP    0
#define BOARD_LCD_SPI_PCLK_HZ            (80 * 1000 * 1000)
#define BOARD_LCD_RGB_ORDER_BGR          0
#define BOARD_ST77916_VENDOR_MADCTL      ((uint8_t)(0x60u | (BOARD_LCD_RGB_ORDER_BGR ? 0x08u : 0u)))

#define BOARD_BAT_CONTROL_GPIO         GPIO_NUM_7
#define BOARD_BAT_CONTROL_LATCH_LEVEL  1

#define BOARD_I2C_SCL                  10
#define BOARD_I2C_SDA                  11
#define BOARD_I2C_PORT                 1
#define BOARD_I2C_FREQ_HZ              400000

#define BOARD_TOUCH_GPIO_INT           GPIO_NUM_4
#define BOARD_TOUCH_GPIO_RST           GPIO_NUM_5

#define BOARD_KEY_GPIO                 GPIO_NUM_6
#define BOARD_KEY_ACTIVE_LEVEL         0

#define BOARD_MIC_I2S_GPIO_BCLK        GPIO_NUM_16
#define BOARD_MIC_I2S_GPIO_WS          GPIO_NUM_2
#define BOARD_MIC_I2S_GPIO_DIN         GPIO_NUM_17

#define BOARD_SPK_I2S_GPIO_BCLK        GPIO_NUM_48
#define BOARD_SPK_I2S_GPIO_WS          GPIO_NUM_38
#define BOARD_SPK_I2S_GPIO_DOUT        GPIO_NUM_47
#define BOARD_SPK_I2S_GPIO_MCLK        GPIO_NUM_15
#define BOARD_AUDIO_PA_EN_GPIO         GPIO_NUM_3
#define BOARD_AUDIO_PA_EN_ACTIVE_LEVEL 1

/*
 * ══════════════════════════════════════════════════════════════════════════════
 * 🔴 编译期拦截：上面「保留引脚清单」里的脚，写了就编不过，且报错自带原因
 * ══════════════════════════════════════════════════════════════════════════════
 *
 * 做法：把这些 GPIO_NUM_x 重定义成一个「调用即编译报错」的函数，函数上挂着
 * `__attribute__((error("…")))`，错误里直接印中文原因。于是应用层 / 派生工程 /
 * AI 现场生成的代码只要写了 GPIO_NUM_45，`idf.py build` 立刻停在这里：
 *
 *     error: call to '_sdg_pin_45_reserved' declared with attribute error:
 *            45 = VDD_SPI 电压选择脚：复位时被拉高会把 SPI flash 供电切到 1.8V，
 *            ROM 连引导层都装不进 ⇒ 整机变砖且无串口
 *
 * ——**原因写在错误信息里**，不需要谁去翻文档才知道为什么不让用。
 *
 * 为什么不只给 #warning：这几类违规在编译期与运行期**都不表现出任何异常**，只有
 * 刷机 / 复位那一刻才发作。一个必然被忽略的警告，等于没有拦。
 *
 * ⚠️ 3 号脚刻意不在拦截名单里：GPIO_NUM_3 是平台层自己要用的合法标识符
 *    （BOARD_AUDIO_PA_EN_GPIO = 功放使能），拦它会连自己一起打。它仍在保留清单内，
 *    由 tools/check_reserved_pins.py + 应用层约定管。
 * ⚠️ 本拦截只认宏名。`#define X_GPIO 45` / `1ULL << 19` / `gpio_set_level(45,…)`
 *    这类**数字写法不会被编译器拦**，由 tools/check_reserved_pins.py 负责
 *    （提交前清单 §8 会跑；派生工程 / AI 生成代码可 --root 扫）。
 * ══════════════════════════════════════════════════════════════════════════════
 */
gpio_num_t _sdg_pin_0_reserved(void)
    __attribute__((error("0 = 启动模式 strap：复位时被拉低会让设备每次上电进下载模式、固件永不运行")));
gpio_num_t _sdg_pin_19_reserved(void)
    __attribute__((error("19 = USB D-：S3 的 USB PHY 只能走 19/20，一配置就当场断线且复位回不来")));
gpio_num_t _sdg_pin_20_reserved(void)
    __attribute__((error("20 = USB D+：S3 的 USB PHY 只能走 19/20，一配置就当场断线且复位回不来")));
gpio_num_t _sdg_pin_43_reserved(void)
    __attribute__((error("43 = UART0 TXD = ROM 下载口：占用会堵死 USB 失效后唯一的保底救砖通道")));
gpio_num_t _sdg_pin_44_reserved(void)
    __attribute__((error("44 = UART0 RXD = ROM 下载口：占用会堵死 USB 失效后唯一的保底救砖通道")));
gpio_num_t _sdg_pin_45_reserved(void)
    __attribute__((error("45 = VDD_SPI 电压选择脚：复位时被拉高会把 SPI flash 供电切到 1.8V，ROM 连引导层都装不进，整机变砖且无串口")));
gpio_num_t _sdg_pin_46_reserved(void)
    __attribute__((error("46 = ROM 日志开关 strap：被拉高会看不到 ROM banner，影响最小但仍属保留脚")));
#undef GPIO_NUM_0
#define GPIO_NUM_0   _sdg_pin_0_reserved()
#undef GPIO_NUM_19
#define GPIO_NUM_19  _sdg_pin_19_reserved()
#undef GPIO_NUM_20
#define GPIO_NUM_20  _sdg_pin_20_reserved()
#undef GPIO_NUM_43
#define GPIO_NUM_43  _sdg_pin_43_reserved()
#undef GPIO_NUM_44
#define GPIO_NUM_44  _sdg_pin_44_reserved()
#undef GPIO_NUM_45
#define GPIO_NUM_45  _sdg_pin_45_reserved()
#undef GPIO_NUM_46
#define GPIO_NUM_46  _sdg_pin_46_reserved()
