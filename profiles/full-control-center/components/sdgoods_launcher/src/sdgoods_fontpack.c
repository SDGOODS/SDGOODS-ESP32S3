/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 平台层（BSP）· 多应用启动器 · 语言包（fontpack）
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

/*
 * sdgoods_fontpack.c —— 语言包（fontpack）实现。接口与设计口径见 sdgoods_fontpack.h。
 *
 * 本文件只做四件事，顺序即代码顺序：
 *   ① 解析 SDGFPACK 容器并**逐字段**重做产物工具的全部结构校验；
 *   ② 原子落盘（.tmp → stat → rename → .meta）；
 *   ③ `lv_font_load()` 两个字号 + **逐码点自检**；
 *   ④ 三条兜底（缺包 / 缺字 / PSRAM 不足）+ 回落英文。
 * 网络不在这里（见头文件「分工」）。
 *
 * ---------------------------------------------------------------------------
 * 从 2026-10-05 的真机探针（tools/fontpack_lab/probe_src/）搬过来的三段
 * ---------------------------------------------------------------------------
 * 那三段已经真机跑通（6/6 PASS），这里只是把它们从"临时诊断"改成"正式实现"：
 *   · `write_bin()`      → `fp_write_atomic()`
 *   · `lv_font_load()`   → `fp_load_one()`
 *   · `glyph_selfcheck()` → `fp_glyph_selfcheck()`
 * 改动只有两处：不再从嵌入数组写，而是从调用方给的字节写；以及多了回读复核。
 *
 * ---------------------------------------------------------------------------
 * 🔴 探针踩过、这里必须继续守的三条（原样搬，别改回去）
 * ---------------------------------------------------------------------------
 * ① **判据必须与被判对象同源**。探针第一版屏上渲染的是**手写**的「中文语言包加载成功
 *    测试」，而自检量的是必需表（269 个）—— 两者不是同一集合，屏上「包/加/功」三个方框、
 *    自检却报 269/269 ok，一个 PASS 掩盖三个缺字。⇒ 本模块里"要验的字符集"**只有一份**：
 *    `sdg_font_required_uc[]`。任何界面/日志想显示"装了什么"，都从这份表取。
 * ② **`fwrite` 返满 ≠ 落盘**。FAT 的目录项、缓冲、掉电都可能让"写成功了"变成谎话。
 *    ⇒ `fp_write_atomic()` 写完必须 `stat` 核长度，并**回读整份重算 sha256** 与容器里
 *    声明的值比对。这是安装路径上唯一能证明"盘上的字节 == 包里的字节"的手段。
 * ③ **挂 `lv_scr_act()` 的对象会被"主页重建"连带删除**。本模块不建任何 LVGL 对象
 *    （那是 P6 的 Language 页的事），但它**持有字体对象** —— 风险同构：
 *    `lv_font_free()` 之后，任何还引用它的界面下一次重绘就是野指针读。
 *    ⇒ 见头文件生命周期那节的硬规则：`load_lang()` 永不释放，换语言必须先 unload。
 */

#include "sdkconfig.h"

#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   /* strcasecmp */
#include <sys/stat.h>
#include <unistd.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"      /* esp_timer_get_time：加载分段耗时探针 */
#include "lvgl.h"
#include "src/misc/lv_fs.h" /* lv_fs_drv_register（自定义内存驱动，见 fp_memfs_ensure） */
#include "mbedtls/sha256.h"

#include "sdgoods_app_sdk.h"
#include "sdgoods_fontpack.h"
#include "sdgoods_i18n.h"

/* 本固件必需码点表。**全工程唯一**的 IMPL 定义点（其余 TU 只 include 拿声明）。 */
#define SDG_FONT_REQUIRED_IMPL
#include "sdg_font_required.h"

static const char *TAG = "fontpack";

/* ===========================================================================
 * 编译期红线：FS 档位没配好 ⇒ 本模块全部功能静默失效
 *
 * `lv_font_load()` 的入参是**路径**（LVGL 8.3 没有"从内存加载"的入口），它走 `lv_fs`，
 * 而 lv_fs 必须先挂 stdio 驱动。2026-10-05 P0 实测：`LETTER=0` 时
 * `lv_fs_drv_register()` 直接 `LV_LOG_WARN` 返回、驱动注册不上，症状与"压根没开这个宏"
 * 完全一样（`lv_font_load` 返回 NULL）—— 排查成本极高。所以在**编译期**就炸。
 * =========================================================================== */
#if !defined(CONFIG_LV_USE_FS_STDIO) || !CONFIG_LV_USE_FS_STDIO
#error "语言包需要 CONFIG_LV_USE_FS_STDIO=y（sdkconfig **与** sdkconfig.defaults 两处同改）。见 docs/LANGUAGE_PACK_PLAN.md §5 风险 #6"
#endif
#if !defined(CONFIG_LV_FS_STDIO_LETTER) || CONFIG_LV_FS_STDIO_LETTER == 0
#error "CONFIG_LV_FS_STDIO_LETTER 不能为 0（为 0 时 lv_fs 驱动注册不上，症状与'没开宏'一样）"
#endif
#if !defined(CONFIG_LV_FS_STDIO_PATH) || !defined(CONFIG_LV_FS_STDIO_PATH)
#error "缺少 CONFIG_LV_FS_STDIO_PATH"
#endif

#define FONT_SUBDIR   "font"
/* 路径缓冲的四个容量。分这么细不是洁癖：本工程把 `-Wformat-truncation` 当**错误**
 * （见 CMake/编译选项），而"拼接可能被截断"正是"写 A 读 B"这类静默错误的温床。
 * 把每个缓冲写到"编译器能证明放得下"为止，警告就消失了，而且不用加任何压警告的 pragma。
 *   DIR_CAP —— 目录：`/appdata/<app_id>/font`（app_id ≤ 32 ⇒ 实际 ~44 B，160 够宽松）
 *   FILE_CAP —— 目录 + **我们自己定的**文件名（`<lang>_<size>.bin[.tmp]`，最长 ~20 B）
 *   LV_CAP  —— `FILE_CAP` + `'S:'` 前缀
 *   REC_CAP —— 目录 + **readdir 给的任意名字**（FAT LFN 最长 255 B）⇒ 必须显著更大 */
#define DIR_CAP       160
#define FILE_CAP      256
#define LV_CAP        288
#define REC_CAP       512
#define SHA_HEX_CAP   65      /* 64 hex + NUL */
#define META_LINE_CAP 128

/* 装包时"回读校验"用的分块暂存大小。
 * 🔴🔴 **它必须来自堆（见 `sdg_fontpack_install` 里那段说明）**：这是整条落盘链上
 *    唯一的大块**栈**数组，而那条链（VFS → FATFS → wear_levelling → esp_partition
 *    → esp_flash）已经深到"7680 B 的栈都会溢出" ⇒ 只能把它从栈上拿下来。
 *    值本身无所谓（2048 只是沿用原值）。 */
#define FP_TMPBUF_BYTES 2048

/* 容器里 charset 段最多允许多少个码点。GB2312 全量 = 6763 汉字 + 符号 ≈ 7000 出头，
 * 取 20000 留一倍余量；同时挡住"拿到 4MB 垃圾也去分配数组"。 */
#define MAX_GLYPHS    20000

/* ===========================================================================
 * 容器结构（与 tools/gen_fontpack.py 的 HDR_FMT/ENT_FMT 逐字段对齐）
 *
 * 这两条 `_Static_assert` 是**编译期**的偏移表校验：注释里写的偏移一旦与结构体不符，
 * 编译就会停在这里，而不是留到真机上表现为"读出来的包是乱的"。
 * 读数一律走下面的 `rd_u16/rd_u32`（显式小端），不直接解引用结构体指针 ——
 * 免掉对齐与字节序两个陷阱。
 * =========================================================================== */
typedef struct __attribute__((packed)) {
    char     magic[8];        /*  0 */
    uint16_t version;         /*  8 */
    uint16_t hdr_len;         /* 10 */
    uint32_t total_len;       /* 12 */
    uint32_t charset_hash;    /* 16 */
    uint32_t glyph_count;     /* 20 */
    char     lang[8];         /* 24 */
    uint8_t  n_entries;       /* 32 */
    uint8_t  r0[3];           /* 33 */
    uint32_t manifest_off;    /* 36 */
    uint32_t manifest_len;    /* 40 */
    uint32_t charset_off;     /* 44 */
    uint32_t charset_len;     /* 48 */
    uint32_t r1[3];           /* 52 */
} fp_hdr_t;

typedef struct __attribute__((packed)) {
    uint8_t  size;            /*  0  字号（px） */
    uint8_t  bpp;             /*  1  位深 */
    uint16_t flags;           /*  2  保留（产物恒 0） */
    uint32_t off;             /*  4 */
    uint32_t len;             /*  8 */
    uint8_t  sha256[32];      /* 12 */
    uint8_t  r[20];           /* 44 */
} fp_ent_t;

_Static_assert(sizeof(fp_hdr_t) == SDG_FONTPACK_HDR_LEN, "容器头必须是 64 B");
_Static_assert(sizeof(fp_ent_t) == SDG_FONTPACK_ENT_LEN, "容器条目必须是 64 B");
_Static_assert(sizeof(fp_hdr_t) + sizeof(fp_ent_t) * SDG_FONTPACK_ENT_MAX == SDG_FONTPACK_PAYLOAD_OFF,
               "载荷起点必须是 576（头 64 + 表 8×64）");
_Static_assert(offsetof(fp_hdr_t, total_len)    == 12, "头部字段偏移与 gen_fontpack.py 不符");
_Static_assert(offsetof(fp_hdr_t, charset_hash) == 16, "头部字段偏移与 gen_fontpack.py 不符");
_Static_assert(offsetof(fp_hdr_t, glyph_count)  == 20, "头部字段偏移与 gen_fontpack.py 不符");
_Static_assert(offsetof(fp_hdr_t, lang)         == 24, "头部字段偏移与 gen_fontpack.py 不符");
_Static_assert(offsetof(fp_hdr_t, n_entries)    == 32, "头部字段偏移与 gen_fontpack.py 不符");
_Static_assert(offsetof(fp_hdr_t, charset_off)  == 44, "头部字段偏移与 gen_fontpack.py 不符");
_Static_assert(offsetof(fp_ent_t, off)          ==  4, "条目字段偏移与 gen_fontpack.py 不符");
_Static_assert(offsetof(fp_ent_t, sha256)       == 12, "条目字段偏移与 gen_fontpack.py 不符");

/* ===========================================================================
 * 运行时 UI 字体指针（唯一真身，见头文件）
 *
 * 初值 = LVGL 自带的 montserrat ⇒ **没有语言包时英文界面与今天完全一致**。
 * `(lv_font_t *)` 去掉 const：montserrat 是 flash 里的 const 对象，本模块从不写它，
 * 只是把指针存起来（写了就崩，见头文件 §3.3 的说明）。
 * =========================================================================== */
/* 本工程（谷仓牧场）的中文是**编译期**烘进来的子集字体，不依赖语言包。
 * sdgoods_fonts.h 把 cn_font_1x 展开成 (*sdg_ui_font_1x)，所以这里先 #undef 掉宏，
 * 直接引用那份 const 字体对象，把两个指针的初值指过去 —— 开机即有中文。
 * 语言包装好后仍可覆盖这两根指针（见 sdgoods_fontpack_apply）。 */
#undef cn_font_14
#undef cn_font_16
extern const lv_font_t cn_font_14;
extern const lv_font_t cn_font_16;
lv_font_t *sdg_ui_font_14 = (lv_font_t *)&cn_font_14;
lv_font_t *sdg_ui_font_16 = (lv_font_t *)&cn_font_16;

/* ===========================================================================
 * 模块状态
 * =========================================================================== */
static volatile sdg_fontpack_state_t s_state        = SDG_FONTPACK_STATE_IDLE;
static volatile int                  s_last_missing = -1;
static volatile bool                 s_inited       = false;

static bool       s_loaded   = false;          /* 有包字体挂着 */
static char       s_lang[SDG_FONTPACK_LANG_MAX] = { 0 };
static lv_font_t *s_f14 = NULL;                /* 本模块**拥有**、负责 free 的两个对象 */
static lv_font_t *s_f16 = NULL;

/* ===========================================================================
 * 小工具：显式小端读数
 * =========================================================================== */
static uint16_t rd_u16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ===========================================================================
 * 路径
 * =========================================================================== */

/** `<appdata 根>/<app_id>/font`，并保证目录存在。`out` 收到**无尾斜杠**的绝对路径。
 *
 * 🔴 `sdgoods_appdata_begin()` 返回的路径**没有尾斜杠**（实现在 app_sdk.c 的
 *    `path_for()`：`snprintf("%s/%s", base, app_id)`），照某些注释拼 `"%s%s"` 会得到
 *    `/appdata/launcherfont/...` —— **写 A 读 B**，而且只有 `lv_font_load()` 返回 NULL
 *    这一个症状，极易误判成"bin 格式不对"。本模块一律用 `"%s/%s"` 显式加斜杠。 */
static esp_err_t fp_dir(char *out, size_t cap)
{
    const esp_app_desc_t *d = esp_app_get_description();
    if (!d || !d->project_name[0]) {
        ESP_LOGE(TAG, "拿不到 esp_app_desc.project_name —— 无法定位 appdata 私有目录");
        return ESP_ERR_INVALID_STATE;
    }
    char base[64];
    /* ⚠️ 身份必须**动态取** esp_app_desc.project_name，不要写死 "launcher"：
     *    同一份代码要同步进 HELLOAPP / 2046 / CALC，写死就变成了"另一个工程写另一个名字"。
     *    （判据：这个数是 `esp_app_desc.project_name`，它就是槽头上的 app_id。） */
    const esp_err_t r = sdgoods_appdata_begin(d->project_name, base, sizeof(base));
    if (r != ESP_OK) {
        return r;   /* ESP_ERR_NOT_FOUND = 本固件没有 appdata 分区，是**正常返回值** */
    }
    const int n = snprintf(out, cap, "%s/%s", base, FONT_SUBDIR);
    if (n < 0 || (size_t)n >= cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (mkdir(out, 0777) != 0 && errno != EEXIST) {
        const int e = errno;
        ESP_LOGE(TAG, "mkdir('%s') 失败 errno=%d", out, e);
        if (e == EINVAL) {
            ESP_LOGE(TAG, "  ↳ EINVAL 多半是 FAT 未开长文件名（CONFIG_FATFS_LFN_HEAP=y）");
        }
        return ESP_FAIL;
    }
    return ESP_OK;
}

/** posix 绝对路径 → lv_fs 路径。
 *
 * 用 `CONFIG_LV_FS_STDIO_PATH` 作前缀剥掉，而不是写死 "/appdata"：
 * 前缀改了（别的工程配了别的挂载点）这里自动跟着对，不会变成"写 A 读 B"。
 * 例：`CONFIG_LV_FS_STDIO_PATH="/appdata"` + `LETTER=83('S')`
 *     ⇒ "/appdata/launcher/font/zh_14.bin" → "S:/launcher/font/zh_14.bin" */
static bool fp_lvfs_path(const char *posix, char *out, size_t cap)
{
    const char *base = CONFIG_LV_FS_STDIO_PATH;
    const size_t bl = strlen(base);
    if (strncmp(posix, base, bl) != 0) {
        ESP_LOGE(TAG, "路径 '%s' 不在 lv_fs 前缀 '%s' 之下 —— lv_font_load 一定读不到", posix, base);
        return false;
    }
    const int n = snprintf(out, cap, "%c:%s", (char)CONFIG_LV_FS_STDIO_LETTER, posix + bl);
    return n > 0 && (size_t)n < cap;
}

/* ===========================================================================
 * sha256
 * =========================================================================== */
void sdg_fontpack_sha256_hex(const void *buf, size_t len, char *out)
{
    static const char *HEX = "0123456789abcdef";
    uint8_t d[32];
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0 /* is224 = false */);
    if (buf && len) {
        mbedtls_sha256_update(&c, (const uint8_t *)buf, len);
    }
    mbedtls_sha256_finish(&c, d);
    mbedtls_sha256_free(&c);
    for (int i = 0; i < 32; i++) {
        out[i * 2]     = HEX[d[i] >> 4];
        out[i * 2 + 1] = HEX[d[i] & 0x0F];
    }
    out[64] = '\0';
}

static void sha256_raw(const void *buf, size_t len, uint8_t out[32])
{
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, (const uint8_t *)buf, len);
    mbedtls_sha256_finish(&c, out);
    mbedtls_sha256_free(&c);
}

/* ===========================================================================
 * UTF-8 码点 / FNV-1a / 必需集覆盖判定
 * =========================================================================== */

/** 从 UTF-8 串里取出下一个码点；返回消耗的字节数（0 = 结束或非法）。 */
static int utf8_next(const char *s, size_t left, uint32_t *out_cp)
{
    if (left == 0) {
        return 0;
    }
    const uint8_t c0 = (uint8_t)s[0];
    if (c0 < 0x80) {
        *out_cp = c0;
        return 1;
    }
    if ((c0 & 0xE0) == 0xC0 && left >= 2) {
        *out_cp = ((uint32_t)(c0 & 0x1F) << 6) | ((uint32_t)s[1] & 0x3F);
        return 2;
    }
    if ((c0 & 0xF0) == 0xE0 && left >= 3) {
        *out_cp = ((uint32_t)(c0 & 0x0F) << 12) | (((uint32_t)s[1] & 0x3F) << 6) |
                  ((uint32_t)s[2] & 0x3F);
        return 3;
    }
    if ((c0 & 0xF8) == 0xF0 && left >= 4) {
        *out_cp = ((uint32_t)(c0 & 0x07) << 18) | (((uint32_t)s[1] & 0x3F) << 12) |
                  (((uint32_t)s[2] & 0x3F) << 6) | ((uint32_t)s[3] & 0x3F);
        return 4;
    }
    return 0;   /* 非法序列：调用方按解码失败处理 */
}

static int cmp_u32(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x < y) ? -1 : (x > y ? 1 : 0);
}

/** FNV-1a 32 over **码点升序、每个码点小端 4 字节** —— 与 gen_fontpack.py 的
 *  `fnv1a32_cps()` 逐字节同算法。产物工具与设备端各写一遍，任何一处改动都会在这里对不上，
 *  这正是我们要的：**hash 不符 ⇒ 直接拒包**，而不是带着一个半懂的结构往下跑。 */
static uint32_t fnv1a32_cps(const uint32_t *cps, uint32_t n)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t cp = cps[i];
        for (int b = 0; b < 4; b++) {
            h ^= (cp >> (8 * b)) & 0xFFu;
            h *= 16777619u;
        }
    }
    return h;
}

/** 把 UTF-8 串解成**升序**码点数组。返回实际个数；负数 = 参数/解码/容量错误。 */
static int utf8_to_cps(const char *s, size_t len, uint32_t *out, uint32_t cap)
{
    uint32_t n = 0;
    size_t   i = 0;
    while (i < len) {
        uint32_t cp = 0;
        const int k = utf8_next(s + i, len - i, &cp);
        if (k == 0) {
            ESP_LOGE(TAG, "charset 段在偏移 %u 处不是合法 UTF-8", (unsigned)i);
            return -1;
        }
        if (n >= cap) {
            ESP_LOGE(TAG, "charset 段码点数超过上限 %u", (unsigned)cap);
            return -2;
        }
        out[n++] = cp;
        i += (size_t)k;
    }
    qsort(out, n, sizeof(uint32_t), cmp_u32);
    return (int)n;
}

/** 包覆盖本固件必需集吗？两边都是升序 ⇒ 归并走一遍，缺的记进 `out_missing`（可空）。
 *  返回缺字个数；返回 -1 表示入参非法。 */
static int pack_covers_required(const uint32_t *cps, uint32_t n, uint32_t *out_missing)
{
    uint32_t miss = 0, i = 0;
    for (uint32_t r = 0; r < (uint32_t)SDG_FONT_REQUIRED_N; r++) {
        const uint32_t want = sdg_font_required_uc[r];
        while (i < n && cps[i] < want) {
            i++;
        }
        if (i >= n || cps[i] != want) {
            if (miss == 0 && out_missing) {
                *out_missing = want;
            }
            miss++;
        }
    }
    return (int)miss;
}

/* ===========================================================================
 * 容器解析
 * =========================================================================== */

typedef struct {
    int      size;
    int      bpp;
    uint32_t off;
    uint32_t len;
    uint8_t  sha[32];
} fp_ent_parsed_t;

typedef struct {
    char            lang[SDG_FONTPACK_LANG_MAX];
    uint32_t        charset_hash;
    uint32_t        glyph_count;
    int             n;
    fp_ent_parsed_t ent[SDG_FONTPACK_ENT_MAX];
} fp_pack_t;

/**
 * 逐字段校验并解析容器。**任何一项不符即返回错误码**，绝不"尽力读一读" ——
 * 一个半懂的结构往下走，结果就是屏上方框或页面卡死，而且看不出是哪一步。
 *
 * 这里重做的是 gen_fontpack.py `parse_container()` 的**全部**结构性检查：
 *   magic / version / hdr_len / total_len==实际长度 / n_entries 上限 /
 *   manifest 与 charset 区间越界 / 每个 entry 区间越界 / 每个 entry 的 sha256 /
 *   重算 charset_hash / glyph_count 与 charset 段一致 / 包 lang 与预期一致。
 */
static esp_err_t fp_parse(const uint8_t *d, size_t n, const char *want_lang, fp_pack_t *out)
{
    if (n < SDG_FONTPACK_PAYLOAD_OFF) {
        ESP_LOGE(TAG, "只有 %u B，连头(%u)+表都不够", (unsigned)n, (unsigned)SDG_FONTPACK_PAYLOAD_OFF);
        return ESP_ERR_INVALID_SIZE;
    }
    const fp_hdr_t *h = (const fp_hdr_t *)d;
    if (memcmp(h->magic, SDG_FONTPACK_MAGIC, 8) != 0) {
        ESP_LOGE(TAG, "magic 不是 'SDGFPACK'（拿错文件了？）");
        return ESP_ERR_INVALID_SIZE;
    }
    const uint16_t ver   = rd_u16(d + 8);
    const uint16_t hlen  = rd_u16(d + 10);
    const uint32_t total = rd_u32(d + 12);
    if (ver != SDG_FONTPACK_VERSION) {
        ESP_LOGE(TAG, "格式版本 %u 不认识（本固件只认 %u）", (unsigned)ver,
                 (unsigned)SDG_FONTPACK_VERSION);
        return ESP_ERR_INVALID_SIZE;
    }
    if (hlen != SDG_FONTPACK_HDR_LEN) {
        ESP_LOGE(TAG, "hdr_len=%u，本固件按 %u 解析", (unsigned)hlen, (unsigned)SDG_FONTPACK_HDR_LEN);
        return ESP_ERR_INVALID_SIZE;
    }
    if (total != n) {
        ESP_LOGE(TAG, "头部 total_len=%u 与实际 %u 不符（传输被截断？）",
                 (unsigned)total, (unsigned)n);
        return ESP_ERR_INVALID_SIZE;
    }
    const uint8_t nent = d[32];
    if (nent > SDG_FONTPACK_ENT_MAX) {
        ESP_LOGE(TAG, "n_entries=%u 超过上限 %u", (unsigned)nent, (unsigned)SDG_FONTPACK_ENT_MAX);
        return ESP_ERR_INVALID_SIZE;
    }
    const uint32_t moff = rd_u32(d + 36), mlen = rd_u32(d + 40);
    const uint32_t coff = rd_u32(d + 44), clen = rd_u32(d + 48);
    if (moff + mlen > n || coff + clen > n) {
        ESP_LOGE(TAG, "manifest 或 charset 区间越界");
        return ESP_ERR_INVALID_SIZE;
    }

    memset(out, 0, sizeof(*out));
    /* lang：容器里是 8 B 定长 NUL 填充。自己数长度（不用 strnlen：它在 IDF 的
     * newlib 头里按 feature 宏开关，跨工具链不一定声明）。 */
    size_t ll = 0;
    while (ll < sizeof(h->lang) && h->lang[ll] != '\0') {
        ll++;
    }
    if (ll == 0 || ll >= SDG_FONTPACK_LANG_MAX) {
        ESP_LOGE(TAG, "容器 lang 段不合法（长度 %u）", (unsigned)ll);
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(out->lang, h->lang, ll);
    out->lang[ll] = '\0';
    if (want_lang && want_lang[0] && strcmp(out->lang, want_lang) != 0) {
        ESP_LOGE(TAG, "包语言 '%s' 与预期 '%s' 不符 —— 拒绝装错语言的包", out->lang, want_lang);
        return ESP_ERR_INVALID_SIZE;
    }
    out->charset_hash = rd_u32(d + 16);
    out->glyph_count  = rd_u32(d + 20);
    out->n            = (int)nent;

    for (int i = 0; i < (int)nent; i++) {
        const uint8_t *e = d + SDG_FONTPACK_HDR_LEN + (size_t)i * SDG_FONTPACK_ENT_LEN;
        fp_ent_parsed_t *pe = &out->ent[i];
        pe->size = e[0];
        pe->bpp  = e[1];
        pe->off  = rd_u32(e + 4);
        pe->len  = rd_u32(e + 8);
        memcpy(pe->sha, e + 12, 32);
        if (pe->len == 0 || (size_t)pe->off + pe->len > n || pe->off < SDG_FONTPACK_PAYLOAD_OFF) {
            ESP_LOGE(TAG, "entry[%d] 区间 [%u,%u) 越界或落在表内", i,
                     (unsigned)pe->off, (unsigned)(pe->off + pe->len));
            return ESP_ERR_INVALID_SIZE;
        }
        uint8_t got[32];
        sha256_raw(d + pe->off, pe->len, got);
        if (memcmp(got, pe->sha, 32) != 0) {
            ESP_LOGE(TAG, "entry[%d]（%dpx）的 sha256 与内容不符 —— 载荷被改过",
                     i, (int)pe->size);
            return ESP_ERR_INVALID_CRC;
        }
    }

    /* charset 段：解成码点 → 重算 hash → 对总数。
     * 这一段是**权威的"包里有哪些字"**，后面的覆盖判定与自检都以它为准。 */
    uint32_t *cps = (uint32_t *)heap_caps_malloc(sizeof(uint32_t) * MAX_GLYPHS, MALLOC_CAP_SPIRAM);
    if (!cps) {
        cps = (uint32_t *)malloc(sizeof(uint32_t) * MAX_GLYPHS);
    }
    if (!cps) {
        ESP_LOGE(TAG, "分配 %u 个码点的解析缓冲失败", (unsigned)MAX_GLYPHS);
        return ESP_ERR_NO_MEM;
    }
    const int ncp = utf8_to_cps((const char *)d + coff, clen, cps, MAX_GLYPHS);
    if (ncp < 0) {
        free(cps);
        return ESP_ERR_INVALID_SIZE;
    }
    if ((uint32_t)ncp != out->glyph_count) {
        ESP_LOGE(TAG, "glyph_count=%u 与 charset 段实际 %d 个码点不符",
                 (unsigned)out->glyph_count, ncp);
        free(cps);
        return ESP_ERR_INVALID_SIZE;
    }
    const uint32_t h2 = fnv1a32_cps(cps, (uint32_t)ncp);
    if (h2 != out->charset_hash) {
        ESP_LOGE(TAG, "charset_hash 与 charset 段不符（头部 %08x / 实算 %08x）",
                 (unsigned)out->charset_hash, (unsigned)h2);
        free(cps);
        return ESP_ERR_INVALID_SIZE;
    }

    /* 落盘**前**的覆盖判定：便宜，且能挡住"语言不对/包太旧"这类错误，
     * 免得把一个注定不能用的包写进盘里（写一次 620 ms，不值得为坏包花）。 */
    uint32_t first_missing = 0;
    const int miss = pack_covers_required(cps, (uint32_t)ncp, &first_missing);
    free(cps);
    if (miss > 0) {
        ESP_LOGE(TAG, "包不覆盖本固件必需集：缺 %d 个，第一个 U+%04X（need=%d glyph=%u）",
                 miss, (unsigned)first_missing, (int)SDG_FONT_REQUIRED_N, (unsigned)out->glyph_count);
        return ESP_ERR_NOT_SUPPORTED;
    }

    ESP_LOGI(TAG, "container ok: lang=%s glyph=%u hash=%08x sizes=%d 覆盖必需集 %d/%d",
             out->lang, (unsigned)out->glyph_count, (unsigned)out->charset_hash, out->n,
             (int)SDG_FONT_REQUIRED_N, (int)SDG_FONT_REQUIRED_N);
    return ESP_OK;
}

/* ===========================================================================
 * 原子落盘
 * =========================================================================== */

/**
 * 原子写：`.tmp` → fwrite → fflush → stat 核长度 → 回读重算 sha256 → rename。
 *
 * 🔴 回读那一步不是"多此一举"：`fwrite` 返满只说明**写进了 VFS 缓冲**。
 *    FAT 的目录项写入、掉电、以及"文件系统的错页"都能让字节不是你以为的那份，
 *    而失败的表现是**重启后方框**（离故障点很远）。回读 + sha256 把判据挪到安装当场。
 * 🔴 `path_final` 只在最后一步才出现 ⇒ 任何中途失败都**不会留下半个正式文件**，
 *    最坏是一份 `.tmp`（开机 `gc_tmp()` 清）。
 */
/** 把一个**已经写好并校验过**的 `.tmp` **覆盖式**就位。
 *
 * 🔴🔴 FATFS 的 `rename()` **不允许覆盖已存在的目标**（errno=17 EEXIST）
 * —— 2026-10-06 真机「坑 T」：只要盘上已经有这一档字号（或 `.meta`），安装就必然
 * 失败在最后一步。真正致命的是**升级路径**：平台换了新包（新 sha），设备下载成功、
 * 校验全部通过、却在 rename 上失败 ⇒ **设备永远是旧包**，而日志看起来像"包坏了"。
 *
 * 三段式，**任何时刻盘上都至少有一份可用的包**：
 *   ① 旧文件 rename 成 `<final>.old`（rename 到**不存在**的目标是允许的）；
 *   ② 新文件 rename 就位；③ 删掉 `.old`。
 * 只有 ② 失败才回滚（把 `.old` 挪回去）—— 那时新包本就没落上。
 * ⚠️ 别图省事直接 `unlink(final)` 再 rename：中间有一个"两份都没有"的窗口。
 *
 * 🔴 **两处都要走它**：`.bin` 各字号 与 `.meta`。首发只修了 `.bin` 那一处，
 *    结果 install 改成在 `zh.meta` 上失败（errno=17）—— 同一个坑的两张脸。
 */
static esp_err_t fp_replace_tmp(const char *path_tmp, const char *path_final)
{
    /* ⚠️ 别用 `snprintf(bak, sizeof(bak), "%s.old", path_final)`：两个缓冲都是
     *    FILE_CAP，编译器（`-Wformat-truncation`，本工程 -Werror）会直接报错。
     *    手工拼 + 显式查长度；越界就退化为"直接删除旧文件"那条路。 */
    char bak[FILE_CAP + 8];
    const size_t flen = strnlen(path_final, FILE_CAP);
    const bool bak_ok = (flen + 5 <= sizeof(bak));
    if (bak_ok) {
        memcpy(bak, path_final, flen);
        memcpy(bak + flen, ".old", 5);
    }

    struct stat stf;
    bool have_old = (stat(path_final, &stf) == 0);
    if (have_old && bak_ok) {
        unlink(bak);                       /* 上一轮残留的 .old 先清掉，否则 ① 也会撞 EEXIST */
        if (rename(path_final, bak) != 0) {
            ESP_LOGW(TAG, "rename('%s' -> '%s.old') 失败 errno=%d ⇒ 退化为直接删除",
                     path_final, path_final, errno);
            unlink(path_final);
            have_old = false;
        }
    }

    if (rename(path_tmp, path_final) != 0) {
        ESP_LOGE(TAG, "rename('%s' -> '%s') 失败 errno=%d", path_tmp, path_final, errno);
        if (have_old) {
            rename(bak, path_final);       /* 回滚：把旧包挪回去，不留"没包"的空窗 */
        }
        return ESP_FAIL;
    }
    if (have_old) {
        unlink(bak);
    }
    return ESP_OK;
}

static esp_err_t fp_write_atomic(const char *path_tmp, const char *path_final,
                                 const uint8_t *data, size_t len, const uint8_t want_sha[32],
                                 char *tmpbuf, size_t tmpcap)
{
    FILE *f = fopen(path_tmp, "wb");
    if (!f) {
        ESP_LOGE(TAG, "fopen('%s','wb') 失败 errno=%d", path_tmp, errno);
        return ESP_FAIL;
    }
    const size_t wr = fwrite(data, 1, len, f);
    fflush(f);
    fclose(f);
    if (wr != len) {
        ESP_LOGE(TAG, "fwrite 只写了 %u/%u B", (unsigned)wr, (unsigned)len);
        unlink(path_tmp);
        return ESP_FAIL;
    }

    struct stat st;
    if (stat(path_tmp, &st) != 0 || (size_t)st.st_size != len) {
        ESP_LOGE(TAG, "stat('%s') 长度 %d != %u —— 落盘没落全", path_tmp,
                 stat(path_tmp, &st) == 0 ? (int)st.st_size : -1, (unsigned)len);
        unlink(path_tmp);
        return ESP_FAIL;
    }

    if (want_sha) {
        f = fopen(path_tmp, "rb");
        if (!f) {
            ESP_LOGE(TAG, "回读 fopen 失败 errno=%d", errno);
            unlink(path_tmp);
            return ESP_FAIL;
        }
        mbedtls_sha256_context c;
        mbedtls_sha256_init(&c);
        mbedtls_sha256_starts(&c, 0);
        size_t done = 0;
        while (done < len) {
            const size_t n = fread(tmpbuf, 1, (tmpcap < (len - done)) ? tmpcap : (len - done), f);
            if (n == 0) {
                break;
            }
            mbedtls_sha256_update(&c, (const uint8_t *)tmpbuf, n);
            done += n;
        }
        fclose(f);
        uint8_t got[32];
        mbedtls_sha256_finish(&c, got);
        mbedtls_sha256_free(&c);
        if (done != len || memcmp(got, want_sha, 32) != 0) {
            ESP_LOGE(TAG, "回读校验失败（读到 %u/%u B，sha %s）—— 盘上的字节 != 包里的字节",
                     (unsigned)done, (unsigned)len, done == len ? "不符" : "长度不足");
            unlink(path_tmp);
            return ESP_FAIL;
        }
    }

    /* 覆盖式就位：FATFS 的 rename 不允许覆盖已存在的目标 ⇒ 必须走三段式。
     * 完整理由见 `fp_replace_tmp()` 的注释（坑 T）。 */
    if (fp_replace_tmp(path_tmp, path_final) != ESP_OK) {
        unlink(path_tmp);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ===========================================================================
 * 元信息文件 `<lang>.meta`（ASCII key=value）
 *
 * 为什么单独存一份、开机不去解析容器：开机路径要尽量短（`init()` 已要 1.8 s），
 * 而"哪个包可用、有哪些字号、各自多大"是几十字节的信息。存成文本还有个附带好处 ——
 * 串口/文件浏览器里直接看得懂，取证不用写解析器。
 * =========================================================================== */

typedef struct {
    char     lang[SDG_FONTPACK_LANG_MAX];
    uint32_t charset_hash;
    uint32_t glyph_count;
    int      n;
    struct {
        int      size;
        int      bpp;
        uint32_t bytes;
        char     sha_hex[SHA_HEX_CAP];
    } ent[SDG_FONTPACK_ENT_MAX];
    char     container_sha_hex[SHA_HEX_CAP];
} fp_meta_t;

static esp_err_t fp_meta_write(const char *dir, const fp_pack_t *pk, const char *cont_sha_hex)
{
    char tmp[FILE_CAP], fin[FILE_CAP];
    snprintf(tmp, sizeof(tmp), "%s/%s.meta.tmp", dir, pk->lang);
    snprintf(fin, sizeof(fin), "%s/%s.meta", dir, pk->lang);

    FILE *f = fopen(tmp, "wb");
    if (!f) {
        ESP_LOGE(TAG, "fopen('%s') 失败 errno=%d", tmp, errno);
        return ESP_FAIL;
    }
    fprintf(f, "v=1\n");
    fprintf(f, "lang=%s\n", pk->lang);
    fprintf(f, "charset_hash=0x%08x\n", (unsigned)pk->charset_hash);
    fprintf(f, "glyph_count=%u\n", (unsigned)pk->glyph_count);
    fprintf(f, "required_n=%d\n", (int)SDG_FONT_REQUIRED_N);
    fprintf(f, "required_hash=0x%08x\n", (unsigned)SDG_FONT_REQUIRED_HASH);
    fprintf(f, "entries=%d\n", pk->n);
    for (int i = 0; i < pk->n; i++) {
        char sh[SHA_HEX_CAP];
        for (int k = 0; k < 32; k++) {
            snprintf(sh + k * 2, 3, "%02x", pk->ent[i].sha[k]);
        }
        fprintf(f, "e%d_size=%d\n", i, pk->ent[i].size);
        fprintf(f, "e%d_bpp=%d\n",  i, pk->ent[i].bpp);
        fprintf(f, "e%d_bytes=%u\n", i, (unsigned)pk->ent[i].len);
        fprintf(f, "e%d_sha256=%s\n", i, sh);
    }
    fprintf(f, "container_sha256=%s\n", cont_sha_hex ? cont_sha_hex : "");
    fflush(f);
    fclose(f);

    /* 🔴 同样要**覆盖式**就位：`zh.meta` 在重装/升级时已经存在，裸 rename 会撞
     * errno=17 —— 与 `.bin` 那一处是同一个坑（见 `fp_replace_tmp()`）。 */
    if (fp_replace_tmp(tmp, fin) != ESP_OK) {
        unlink(tmp);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t fp_meta_read(const char *dir, const char *lang, fp_meta_t *out)
{
    char path[FILE_CAP];
    snprintf(path, sizeof(path), "%s/%s.meta", dir, lang);
    FILE *f = fopen(path, "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    memset(out, 0, sizeof(*out));
    out->n = -1;
    char line[META_LINE_CAP];
    int  nent = -1;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *k = line;
        char *v = eq + 1;
        v[strcspn(v, "\r\n")] = '\0';
        if (strcmp(k, "lang") == 0) {
            snprintf(out->lang, sizeof(out->lang), "%s", v);
        } else if (strcmp(k, "charset_hash") == 0) {
            out->charset_hash = (uint32_t)strtoul(v, NULL, 0);
        } else if (strcmp(k, "glyph_count") == 0) {
            out->glyph_count = (uint32_t)strtoul(v, NULL, 0);
        } else if (strcmp(k, "entries") == 0) {
            nent = atoi(v);
        } else if (strcmp(k, "container_sha256") == 0) {
            snprintf(out->container_sha_hex, sizeof(out->container_sha_hex), "%s", v);
        } else if (k[0] == 'e' && k[1] >= '0' && k[1] <= '9') {
            const int i = k[1] - '0';
            const char *field = strchr(k + 1, '_');
            if (!field || i < 0 || i >= SDG_FONTPACK_ENT_MAX) {
                continue;
            }
            field++;
            if (strcmp(field, "size") == 0) {
                out->ent[i].size = atoi(v);
            } else if (strcmp(field, "bpp") == 0) {
                out->ent[i].bpp = atoi(v);
            } else if (strcmp(field, "bytes") == 0) {
                out->ent[i].bytes = (uint32_t)strtoul(v, NULL, 0);
            } else if (strcmp(field, "sha256") == 0) {
                snprintf(out->ent[i].sha_hex, sizeof(out->ent[i].sha_hex), "%s", v);
            }
        }
    }
    fclose(f);

    if (nent <= 0 || nent > SDG_FONTPACK_ENT_MAX || out->lang[0] == '\0') {
        ESP_LOGE(TAG, "元信息 '%s' 不完整（entries=%d lang='%s'）", path, nent, out->lang);
        return ESP_ERR_INVALID_SIZE;
    }
    out->n = nent;
    return ESP_OK;
}

/* ===========================================================================
 * 安装（落盘）
 * =========================================================================== */

esp_err_t sdg_fontpack_install(const void *buf, size_t len, const char *want_sha256_hex)
{
    if (!buf || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len > SDG_FONTPACK_MAX_BYTES) {
        ESP_LOGE(TAG, "整包 %u B 超过上限 %u B —— 拒绝（拿错文件了？）",
                 (unsigned)len, (unsigned)SDG_FONTPACK_MAX_BYTES);
        return ESP_ERR_INVALID_ARG;
    }

    /* ① 传输层完整性。平台下发的 sha256 是整包的口径，与下面每个字号的 sha256 不是一回事：
     *    前者挡"路上坏了"，后者挡"包内部被改过"。两者都要。 */
    if (want_sha256_hex && want_sha256_hex[0]) {
        char got[SHA_HEX_CAP];
        sdg_fontpack_sha256_hex(buf, len, got);
        if (strcasecmp(got, want_sha256_hex) != 0) {
            ESP_LOGE(TAG, "整包 sha256 不符：期望 %s，实算 %s —— 传输损坏，丢弃",
                     want_sha256_hex, got);
            return ESP_ERR_INVALID_CRC;
        }
    }

    char dir[DIR_CAP];
    esp_err_t r = fp_dir(dir, sizeof(dir));
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "定位语言包目录失败（%s）—— appdata 不可用就装不了", esp_err_to_name(r));
        return r;
    }

    /* ② 容器结构 */
    fp_pack_t pk;
    r = fp_parse((const uint8_t *)buf, len, NULL, &pk);
    if (r != ESP_OK) {
        return r;
    }

    /* ③ 逐字号原子落盘 */
    /* 🔴🔴 `tmpbuf` **必须放堆、不能放栈**（2026-10-12 真机定案，整个「切不过去」bug 的最后一环）：
     *    它只用在 `fp_write_atomic()` 里做"回读校验时按块读文件"的暂存 ——
     *    **纯数据**，既不是写 Flash 的源、也不跨任务共享 ⇒ 放哪都语义安全。
     *    但它是**整条落盘链上唯一的大块栈数组**，而这条链已经深到顶天花板：
     *    本函数下面压着 `fopen/fwrite → VFS → FATFS → wear_levelling →
     *    esp_partition → esp_flash`，再叠这 2 KB 栈数组 ⇒
     *    实测 **7680 B 的栈都会溢出**（日志 `A stack overflow in task lang_dl`），
     *    而语言页开着时**内部 RAM 最大连续块只有 7680 B、要不到 8192** ——
     *    ⇒ "栈不够"这件事**没有别的出路，只能把这 2 KB 从栈上拿下来**。
     *    ⚠️ 别改成 `static`：那是 2 KB **常驻**内部 BSS，而内部 RAM 恰恰是这里最缺的东西
     *      （2.1.74 用静态 8 KB 栈试过，直接把 LCD 的 bounce buffer 饿死、满屏 draw_bitmap FAILED）。
     *    `malloc` 在本工程是"先内部、不够再 PSRAM"，正好合适。 */
    char *tmpbuf = (char *)malloc(FP_TMPBUF_BYTES);
    if (!tmpbuf) {
        ESP_LOGE(TAG, "落盘暂存 %u B 分配失败 —— 装不了包", (unsigned)FP_TMPBUF_BYTES);
        return ESP_ERR_NO_MEM;
    }
    int  written = 0;
    for (int i = 0; i < pk.n; i++) {
        char ptmp[FILE_CAP], pfin[FILE_CAP];
        snprintf(ptmp, sizeof(ptmp), "%s/%s_%d.bin.tmp", dir, pk.lang, (int)pk.ent[i].size);
        snprintf(pfin, sizeof(pfin), "%s/%s_%d.bin",     dir, pk.lang, (int)pk.ent[i].size);
        r = fp_write_atomic(ptmp, pfin, (const uint8_t *)buf + pk.ent[i].off, pk.ent[i].len,
                            pk.ent[i].sha, tmpbuf, FP_TMPBUF_BYTES);
        if (r != ESP_OK) {
            ESP_LOGE(TAG, "第 %d 个字号（%dpx）落盘失败 —— 回滚本轮已写的文件", i, pk.ent[i].size);
            /* 回滚：把本轮已 rename 成功的删掉，不留"半新半旧"的包。
             * ⚠️ 只在**本轮**范围内回滚；上一轮成功装的包如果语言不同，保持原样。 */
            for (int k = 0; k < written; k++) {
                char back[FILE_CAP];
                snprintf(back, sizeof(back), "%s/%s_%d.bin", dir, pk.lang, (int)pk.ent[k].size);
                unlink(back);
            }
            free(tmpbuf);
            return r;
        }
        written++;
    }
    free(tmpbuf);

    /* ④ 元信息**最后**写：它是"这个包完整可用"的提交点。
     *    前 ③ 步中途掉电 ⇒ 只有 .bin 没有 .meta ⇒ 开机按"没装"处理。 */
    char cont_sha[SHA_HEX_CAP];
    sdg_fontpack_sha256_hex(buf, len, cont_sha);
    r = fp_meta_write(dir, &pk, cont_sha);
    if (r != ESP_OK) {
        return r;
    }

    ESP_LOGI(TAG, "installed '%s' %d size(s) -> %s（container %u B, sha %s）",
             pk.lang, pk.n, dir, (unsigned)len, cont_sha);
    return ESP_OK;
}

esp_err_t sdg_fontpack_install_file(const char *path, const char *sha256_hex)
{
    if (!path || !path[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "fopen('%s','rb') 失败 errno=%d", path, errno);
        return ESP_ERR_NOT_FOUND;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) {
        ESP_LOGE(TAG, "stat('%s') 失败或文件为空", path);
        fclose(f);
        return ESP_ERR_NOT_FOUND;
    }
    const size_t len = (size_t)st.st_size;
    if (len > SDG_FONTPACK_MAX_BYTES) {
        ESP_LOGE(TAG, "'%s' 有 %u B，超过上限", path, (unsigned)len);
        fclose(f);
        return ESP_ERR_INVALID_ARG;
    }
    /* 放 PSRAM：102 KB~1.65 MB 都不该去挤内部 RAM（UI/LVGL 全在那边）。 */
    uint8_t *buf = (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (!buf) {
        buf = (uint8_t *)malloc(len);
    }
    if (!buf) {
        ESP_LOGE(TAG, "分配 %u B 读缓冲失败", (unsigned)len);
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    const size_t rd = fread(buf, 1, len, f);
    fclose(f);
    if (rd != len) {
        ESP_LOGE(TAG, "只读到 %u/%u B", (unsigned)rd, (unsigned)len);
        free(buf);
        return ESP_FAIL;
    }
    const esp_err_t r = sdg_fontpack_install(buf, len, sha256_hex);
    free(buf);
    return r;
}

/* ===========================================================================
 * 加载
 * =========================================================================== */

/** 逐码点自检 —— 方案 §3.2 的安全阀，也是**权威判据**。
 *  返回缺字数；`first_missing` 收第一个缺的码点（一眼看出缺哪类字）。 */
static int fp_glyph_selfcheck(const lv_font_t *f, uint32_t *first_missing)
{
    int miss = 0;
    if (first_missing) {
        *first_missing = 0;
    }
    for (int i = 0; i < (int)SDG_FONT_REQUIRED_N; i++) {
        lv_font_glyph_dsc_t d = { 0 };
        /* 🔴 判据写成 `!found || d.is_placeholder`，并**不依赖**"回调在哪种路径返回什么"。
         *    本工程实际的字体（montserrat 与 lv_font_conv 产物）都走
         *    `lv_font_get_glyph_dsc_fmt_txt`，缺字时 `if(!gid) return false`
         *    （components/lvgl/src/font/lv_font_fmt_txt.c:157）⇒ 只判返回值今天就能工作，
         *    与真机 `自检 283/283 ok, 0 missing` 的实测一致。
         *    加 is_placeholder 的价值是**不赌这条实现细节**：LVGL 顶层在
         *    `LV_USE_FONT_PLACEHOLDER=y`（本工程确实开着）时还有一条"某一层字体自带
         *    placeholder"的分支会 **return true**（lv_font.c 的 placeholder_font），
         *    那时只判返回值就会把"一屏方框"判成"0 missing"。
         * 🔴 `d = { 0 }` **不是可省的**：fmt_txt 缺字时**根本不写 dsc_out**（直接 return false），
         *    此时读未初始化的 is_placeholder 是未初始化读。 */
        const bool ok = lv_font_get_glyph_dsc(f, &d, sdg_font_required_uc[i], 0);
        if (!ok || d.is_placeholder) {
            if (miss == 0 && first_missing) {
                *first_missing = sdg_font_required_uc[i];
            }
            miss++;
            if (miss <= 8) {
                ESP_LOGW(TAG, "缺码点 U+%04X%s", (unsigned)sdg_font_required_uc[i],
                         ok ? "（placeholder：该层字体缺此字形）" : "");
            }
        }
    }
    return miss;
}

/* ===========================================================================
 * 内存 FS 驱动（`lv_font_load` 的提速关键，2026-10-06）
 *
 * 🔴 为什么要有它（真机数据说话）：软复位到主页 6.0 s，语言包独占 **1770 ms**，
 *    而一个 45 KB 的字号要花 ~800 ms —— 纯读盘绝不该这么慢（壁纸 262 KB 的
 *    「读 + sha256 + lodepng 解码」合计才 250 ms）。
 *    慢在哪：`lv_font_load()` 走 `lv_fs` 的 stdio 驱动，它对**每个字形**都是
 *    `lv_fs_seek()` + `lv_fs_read()`（lv_font_loader.c 的 358/424 行）⇒ 499 个字形
 *    = **499 次 FAT 簇链遍历 + 499 次 fread**（小 IO，无任何批量性）。
 *
 * 修法：**把整份字体一次 fread 进 PSRAM，再让 lv_font_load 在内存里 seek/read**。
 *    LVGL 8.3 没有"从内存加载字体"的入口，但 lv_fs 允许注册**自定义驱动** ——
 *    注册一个 letter = 'M' 的内存驱动：open 挂上缓冲、read = memcpy、seek = 改偏移。
 *    499 次"FAT 往返"就此变成 499 次指针运算。
 *
 * ⚠️ 三条硬约束，都不难满足但都得知道：
 *   ① letter **不能为 0**（`lv_fs_drv_register` 会静默不注册，症状与"没开宏"一样，
 *      工程踩过，见本文件顶部编译期红线那节）；也不能撞 stdio 驱动的 letter。
 *   ② `lv_font_load` 只用 open/seek/read/close（**不用** size/tell）⇒ 驱动只需这 4 个回调。
 *   ③ 字形数据是**复制**进 lv_font_load 自己分配的缓冲的（lv_font_loader.c 的
 *      `lv_fs_read(fp, &glyph_bmp[cur_bmp_size], ...)`）⇒ 加载返回后源文件缓冲可以
 *      立刻 free，字体对象与它无关。
 *
 * 失败回退：注册不上 / 分配不出缓冲时，走原来的 FAT 路径（`fp_load_one_via_file`），
 *   功能完全一致、只是慢 ⇒ **任何情况下都不会因为提速而装不上语言包**。
 * =========================================================================== */

#define FP_MEM_LETTER      'M'
/* 预处理期**不能**比较字符常量（`#if 'M' == 77` 会报
   "missing binary operator before token"）⇒ 撞车检查用数值另写一个宏。
   两者必须一致，用一条 _Static_assert 钉住（编译期就能发现改了一个忘改另一个）。 */
#define FP_MEM_LETTER_VAL  77
_Static_assert(FP_MEM_LETTER_VAL == (int)'M', "FP_MEM_LETTER_VAL 必须与 FP_MEM_LETTER 一致");

#if defined(CONFIG_LV_FS_STDIO_LETTER) && (CONFIG_LV_FS_STDIO_LETTER == FP_MEM_LETTER_VAL)
#error "内存 FS 的 letter 'M' 与 stdio 驱动撞车 —— 改 FP_MEM_LETTER(_VAL) 或 CONFIG_LV_FS_STDIO_LETTER"
#endif

typedef struct {
    const uint8_t *data;
    size_t         size;
    size_t         pos;
} fp_mem_file_t;

/* 单文件即可：加载是**串行**的（一次只载一个字号），且载完就不再需要。
 * 🔴 不用 `static` 局部：回调要的是"open 返回的那个指针"，静态最省事也最安全。 */
static fp_mem_file_t s_memf;
static bool          s_memfs_on;

static void *fp_mem_open(lv_fs_drv_t *drv, const char *path, lv_fs_mode_t mode)
{
    (void)drv;
    (void)path;            /* 只有一个"文件"：不看路径，open 就是挂当前缓冲 */
    if (mode != LV_FS_MODE_RD) {
        return NULL;
    }
    if (!s_memf.data || s_memf.size == 0) {
        return NULL;
    }
    s_memf.pos = 0;
    return &s_memf;
}

static lv_fs_res_t fp_mem_close(lv_fs_drv_t *drv, void *file_p)
{
    (void)drv;
    (void)file_p;
    return LV_FS_RES_OK;
}

static lv_fs_res_t fp_mem_read(lv_fs_drv_t *drv, void *file_p, void *buf, uint32_t btr, uint32_t *br)
{
    (void)drv;
    fp_mem_file_t *f = (fp_mem_file_t *)file_p;
    if (!f || !f->data) {
        return LV_FS_RES_FS_ERR;
    }
    uint32_t n = btr;
    if (f->pos >= f->size) {
        n = 0;
    } else if ((size_t)n > f->size - f->pos) {
        n = (uint32_t)(f->size - f->pos);
    }
    if (n) {
        memcpy(buf, f->data + f->pos, n);
        f->pos += n;
    }
    if (br) {
        *br = n;
    }
    return LV_FS_RES_OK;
}

static lv_fs_res_t fp_mem_seek(lv_fs_drv_t *drv, void *file_p, uint32_t pos, lv_fs_whence_t whence)
{
    (void)drv;
    fp_mem_file_t *f = (fp_mem_file_t *)file_p;
    if (!f) {
        return LV_FS_RES_FS_ERR;
    }
    /* `pos` 是 uint32_t ⇒ 恒非负，别写 `(int64_t)pos < 0`（`-Wtype-limits` 会报
       "comparison is always false"）。超尾是允许的：下一次 read 读到 0 字节即可，
       stdio 驱动也是这个语义（lv_font_load 只往前 seek，不会真超）。 */
    switch (whence) {
    case LV_FS_SEEK_SET: f->pos = (size_t)pos;          break;
    case LV_FS_SEEK_CUR: f->pos += (size_t)pos;         break;
    case LV_FS_SEEK_END: f->pos = f->size + (size_t)pos; break;
    default:             return LV_FS_RES_INV_PARAM;
    }
    return LV_FS_RES_OK;
}

static lv_fs_res_t fp_mem_tell(lv_fs_drv_t *drv, void *file_p, uint32_t *pos_p)
{
    (void)drv;
    fp_mem_file_t *f = (fp_mem_file_t *)file_p;
    if (!f || !pos_p) {
        return LV_FS_RES_FS_ERR;
    }
    *pos_p = (uint32_t)f->pos;
    return LV_FS_RES_OK;
}

/** 注册一次，幂等。返回 false = 注册不上 ⇒ 调用方走 FAT 回退路径。 */
static bool fp_memfs_ensure(void)
{
    if (s_memfs_on) {
        return true;
    }
    static lv_fs_drv_t drv;          /* 🔴 必须静态：lv_fs 只存指针，不拷结构体 */
    lv_fs_drv_init(&drv);
    drv.letter      = FP_MEM_LETTER;
    drv.cache_size  = 0;             /* 内存里读还要什么缓存 */
    drv.open_cb     = fp_mem_open;
    drv.close_cb    = fp_mem_close;
    drv.read_cb     = fp_mem_read;
    drv.seek_cb     = fp_mem_seek;
    drv.tell_cb     = fp_mem_tell;
    drv.write_cb    = NULL;          /* 只读 */
    drv.dir_open_cb = NULL;
    if (!lv_fs_is_ready(FP_MEM_LETTER)) {
        lv_fs_drv_register(&drv);
    }
    /* 🔴 注册不等于可用 —— `lv_fs_is_ready` 是真判据（letter=0 那次就是注册了却查不到）。
     *    别拿"调用了 register"当成功（红线 §A：回显≠真值）。 */
    s_memfs_on = lv_fs_is_ready(FP_MEM_LETTER);
    ESP_LOGI(TAG, "memfs: letter='%c' ready=%d", FP_MEM_LETTER, (int)s_memfs_on);
    return s_memfs_on;
}

static int64_t fp_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/** 载一个字号并自检。成功返回字体指针；失败返回 NULL 并**保证不残留**半加载的字形。
 *
 * 🔴 2026-10-06：默认走**内存驱动**路径（一次 fread + 内存 seek/read），
 *    任何一步拿不到资源就回退到 FAT 路径 —— 提速绝不能变成"装不上"。
 *    分段耗时打在日志里（`read=/load=/check=`），下次再慢可以直接看是哪一段。 */
static lv_font_t *fp_load_one(const char *dir, const char *lang, int size)
{
    char posix[FILE_CAP], lvpath[LV_CAP];
    snprintf(posix, sizeof(posix), "%s/%s_%d.bin", dir, lang, size);
    if (!fp_lvfs_path(posix, lvpath, sizeof(lvpath))) {
        return NULL;
    }
    struct stat st;
    if (stat(posix, &st) != 0) {
        ESP_LOGW(TAG, "缺文件 '%s'", posix);
        return NULL;
    }
    if (st.st_size <= 0 || st.st_size > (8 * 1024 * 1024)) {
        ESP_LOGE(TAG, "'%s' 长度 %ld 不合理", posix, (long)st.st_size);
        return NULL;
    }

    int64_t  t_read = 0, t_load = 0, t_check = 0;
    uint8_t *buf = NULL;
    lv_font_t *f = NULL;
    const char *via = "fat";

    if (fp_memfs_ensure()) {
        const int64_t t0 = fp_now_ms();
        buf = (uint8_t *)malloc((size_t)st.st_size);   /* PSRAM（见 sdgoods_lvgl 的分配器口径） */
        if (buf) {
            FILE *fp = fopen(posix, "rb");
            if (fp) {
                const size_t rd = fread(buf, 1, (size_t)st.st_size, fp);
                fclose(fp);
                if (rd == (size_t)st.st_size) {
                    t_read = fp_now_ms() - t0;
                    const int64_t t1 = fp_now_ms();
                    s_memf.data = buf;
                    s_memf.size = (size_t)st.st_size;
                    s_memf.pos  = 0;
                    /* 路径随便给：内存驱动不看路径，只要 letter 对得上。 */
                    char mempath[16];
                    snprintf(mempath, sizeof(mempath), "%c:/%s_%d.bin", FP_MEM_LETTER, lang, size);
                    f = lv_font_load(mempath);
                    t_load = fp_now_ms() - t1;
                    via = "mem";
                } else {
                    ESP_LOGW(TAG, "只读到 %u/%ld B ⇒ 回退 FAT 路径", (unsigned)rd, (long)st.st_size);
                }
            }
        }
    }

    if (!f) {
        /* 回退：与提速前**完全一样**的路径。 */
        const int64_t t1 = fp_now_ms();
        f = lv_font_load(lvpath);
        t_load += fp_now_ms() - t1;
    }
    free(buf);      /* 🔴 字形数据已被 lv_font_load 复制走（见本节顶部的说明 ③） */
    s_memf.data = NULL;
    s_memf.size = 0;
    s_memf.pos  = 0;

    if (!f) {
        ESP_LOGE(TAG, "lv_font_load('%s') 返回 NULL（%ld B）—— 格式/内存问题", lvpath, (long)st.st_size);
        return NULL;
    }

    const int64_t t2 = fp_now_ms();
    uint32_t first_missing = 0;
    const int miss = fp_glyph_selfcheck(f, &first_missing);
    t_check = fp_now_ms() - t2;
    if (miss > 0) {
        ESP_LOGE(TAG, "%dpx 自检缺 %d/%d 个字（第一个 U+%04X）—— **拒用整个包**，回落英文",
                 size, miss, (int)SDG_FONT_REQUIRED_N, (unsigned)first_missing);
        s_last_missing = miss;
        lv_font_free(f);
        return NULL;
    }
    ESP_LOGI(TAG, "%dpx loaded via=%s: %ld B read=%lldms load=%lldms check=%lldms | line_height=%d "
                  "base_line=%d，自检 %d/%d ok, 0 missing",
             size, via, (long)st.st_size, (long long)t_read, (long long)t_load, (long long)t_check,
             (int)f->line_height, (int)f->base_line,
             (int)SDG_FONT_REQUIRED_N, (int)SDG_FONT_REQUIRED_N);
    return f;
}

void sdg_fontpack_detach(void)
{
    /* 🔴 只换指针、**不释放**。这一步之后屏上对象**仍然**引用着包里的字体 ——
     *    必须在"重建界面 / 撤层"之后再来一次 `sdg_fontpack_release()` 才安全。
     *    为什么要拆：界面是在**建屏那一刻**抓取 `sdg_ui_font_14` 的值的
     *    （`&cn_font_14` 展开成 `sdg_ui_font_14`，见 sdgoods_fonts.h）。所以
     *    「换指针」必须早于「重建」，否则新建出来的 label 抓的正是马上要被 free 的那份。 */
    sdg_ui_font_14 = (lv_font_t *)&cn_font_14;
    sdg_ui_font_16 = (lv_font_t *)&cn_font_16;
}

void sdg_fontpack_release(void)
{
    if (!s_loaded && !s_f14 && !s_f16) {
        s_state = SDG_FONTPACK_STATE_IDLE;
        return;
    }
    /* 🔴 调用前必须已经 detach + 重建完毕：此刻屏上不允许还有任何对象引用这些字体。 */
    if (s_f14) {
        lv_font_free(s_f14);   /* 同一个对象可能同时被两个指针指（降级路径），下面判重 */
        if (s_f16 == s_f14) {
            s_f16 = NULL;
        }
        s_f14 = NULL;
    }
    if (s_f16) {
        lv_font_free(s_f16);
        s_f16 = NULL;
    }
    s_loaded = false;
    s_lang[0] = '\0';
    s_state = SDG_FONTPACK_STATE_IDLE;
    ESP_LOGI(TAG, "released —— 包字体已 free（UI 字体此前已 detach 回 montserrat）");
}

void sdg_fontpack_unload(void)
{
    /* 无界面的场合（开机初始化 / lang='en' 语义）才用这个「一步版」。
     * 🔴 **屏上已经有界面时不要用** —— 必须走 detach → 重建 → release 三步，
     *    否则就是 use-after-free（见 sdg_fontpack_detach() 的注释与头文件生命周期）。 */
    sdg_fontpack_detach();
    sdg_fontpack_release();
}

esp_err_t sdg_fontpack_load_lang(const char *lang)
{
    if (!lang) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 英文（或空）= 不需要语言包 ⇒ 卸载语义。开机/切回英文走同一条路。 */
    if (lang[0] == '\0' || strcmp(lang, "en") == 0) {
        sdg_fontpack_unload();
        return ESP_OK;
    }
    if (strlen(lang) >= SDG_FONTPACK_LANG_MAX) {
        ESP_LOGE(TAG, "语言码 '%s' 超过 %d 字符", lang, SDG_FONTPACK_LANG_MAX - 1);
        return ESP_ERR_INVALID_ARG;
    }
    if (s_loaded) {
        if (strcmp(s_lang, lang) == 0) {
            return ESP_OK;    /* 幂等 */
        }
        /* 🔴 换语言必须显式两步（见头文件生命周期）：这里**拒绝**，
         *    而不是"顺手 free 掉旧的" —— 屏上很可能还有对象引用着旧字体。 */
        ESP_LOGE(TAG, "已经加载了 '%s'，不能直接换成 '%s' —— 先删掉引用字体的界面，"
                      "再调 sdg_fontpack_unload()", s_lang, lang);
        return ESP_ERR_INVALID_STATE;
    }

    char dir[DIR_CAP];
    esp_err_t r = fp_dir(dir, sizeof(dir));
    if (r != ESP_OK) {
        /* 没有 appdata 分区（单应用精简分区表）⇒ 这个固件根本装不了包。
         * 这是**正常返回值**，不是异常：回落英文，什么都不做。 */
        ESP_LOGW(TAG, "appdata 不可用（%s）⇒ 语言包不可用，保持英文", esp_err_to_name(r));
        s_state = SDG_FONTPACK_STATE_NOT_INSTALLED;
        return ESP_OK;
    }

    fp_meta_t m;
    r = fp_meta_read(dir, lang, &m);
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "本地没有 '%s' 语言包（%s）⇒ 保持英文", lang, esp_err_to_name(r));
        s_state = SDG_FONTPACK_STATE_NOT_INSTALLED;
        return ESP_OK;
    }

    /* PSRAM 门。`lv_font_load` 会把整份字体读进 RAM（按 §1 的分配器口径 >16KB 自动落
     * PSRAM）。用"文件大小 ×3 + 64 KB"当粗估：字形位图 + 描述符数组 + kern + 对齐余量。
     * ⚠️ 这只是**事前闸**，不是判据 —— 真正的判据是 lv_font_load 返回非 NULL 且自检为 0。 */
    size_t need = 64u * 1024u;
    for (int i = 0; i < m.n; i++) {
        need += (size_t)m.ent[i].bytes * 3u;
    }
    const size_t free_ps = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    if (free_ps < need) {
        ESP_LOGW(TAG, "PSRAM 空闲 %u KB < 估计需要 %u KB —— 降级为单字号",
                 (unsigned)(free_ps / 1024), (unsigned)(need / 1024));
    }

    /* 加载顺序 = 字号**从大到小**（UI 主字号优先）。
     * 降级语义（方案 §4 第三条）：两个都载 → 只载 16 → 只载 14 → 回落英文。
     * ⚠️ 只载 16 时，14px 指针**也指向那份 16px 字体**：字号略大于设计值，但字形是对的。
     *    宁可略大也不要方框 —— 这是刻意的取舍。 */
    int sizes[SDG_FONTPACK_ENT_MAX];
    int ns = 0;
    for (int i = 0; i < m.n; i++) {
        sizes[ns++] = m.ent[i].size;
    }
    for (int i = 1; i < ns; i++) {          /* 简单插入排序：降序 */
        const int v = sizes[i];
        int j = i - 1;
        while (j >= 0 && sizes[j] < v) {
            sizes[j + 1] = sizes[j];
            j--;
        }
        sizes[j + 1] = v;
    }

    lv_font_t *f16 = NULL, *f14 = NULL;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt == 0 && free_ps < need) {
            continue;                        /* 整包估计放不下 ⇒ 直接降级 */
        }
        for (int i = 0; i < ns; i++) {
            if (attempt == 1 && sizes[i] != 16) {
                continue;                    /* 只试 16 */
            }
            if (attempt == 2 && sizes[i] != 14) {
                continue;                    /* 只试 14 */
            }
            lv_font_t *f = fp_load_one(dir, lang, sizes[i]);
            if (!f) {
                if (attempt == 0) {
                    /* 整包路径失败：先把已载的那个放掉，再走降级 —— 不要两种策略各留一半。 */
                    if (f16) { lv_font_free(f16); f16 = NULL; }
                    if (f14) { lv_font_free(f14); f14 = NULL; }
                }
                break;
            }
            if (sizes[i] == 16) {
                if (!f16) f16 = f;
            } else if (sizes[i] == 14) {
                if (!f14) f14 = f;
            } else if (!f16) {
                f16 = f;                     /* 只有别的字号：当成主字号 */
            } else if (!f14) {
                f14 = f;
            } else {
                lv_font_free(f);             /* 多余的字号：本模块只用两个指针，放掉 */
            }
        }
        if (f16 || f14) {
            break;
        }
    }

    if (!f16 && !f14) {
        /* 一条也没载上 ⇒ 回落英文。state 已在 fp_load_one 里区分了"文件缺"与"缺字"，
         * 这里只在"什么都没拿到"时给一个兜底说法。 */
        if (s_state == SDG_FONTPACK_STATE_IDLE) {
            s_state = SDG_FONTPACK_STATE_CORRUPT;
        }
        ESP_LOGW(TAG, "语言包 '%s' 未能载入任何一个字号 ⇒ 回落英文", lang);
        return ESP_OK;
    }

    if (!f14) {
        f14 = f16;      /* 借用：字形够用 > 字号精确（上面已说明） */
    }
    if (!f16) {
        f16 = f14;
    }
    s_f16 = f16;
    s_f14 = f14;
    sdg_ui_font_16 = f16;
    sdg_ui_font_14 = f14;
    snprintf(s_lang, sizeof(s_lang), "%s", lang);
    s_loaded = true;
    s_last_missing = 0;
    s_state  = SDG_FONTPACK_STATE_LOADED;
    /* ⚠️ 别把这行写成 '"zh loaded"（硬编码语言码）—— 本模块是要被复用到
     *    HELLOAPP / 2046 / CALC 的，将来加载 'ja' 时它会打出误导人的日志。
     *    语言码一律从 `lang` 变量取（与 `snprintf(s_lang, ...)` 用的是同一个值）。 */
    ESP_LOGI(TAG, "pack '%s' loaded（glyph=%u hash=%08x）required=%d/%d ok", lang,
             (unsigned)m.glyph_count, (unsigned)m.charset_hash,
             (int)SDG_FONT_REQUIRED_N, (int)SDG_FONT_REQUIRED_N);
    return ESP_OK;
}

esp_err_t sdg_fontpack_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    s_inited = true;
    sdg_fontpack_gc_tmp();
    /* 语言来自 i18n 平台层（NVS ns `sdgoods` / 键 `lang`）。本模块**不读 NVS**：
     * "用户想用什么语言"和"字库能不能用"是两件事，前者归 i18n，后者归这里。
     * 这样回落英文时**不会**去改 NVS —— 正是方案 §4 要的那条纪律。
     * ⚠️ 但"悬空的 zh 偏好"必须有人收：语言在 NVS、字库在 appdata，删 / 重装 launcher
     *    只清后者 ⇒ 下次开机会是"中文文案 + Montserrat" = 满屏方框（2026-10-19 实测）。
     *    收尾在**宿主**：`main/launcher_main.c` 的 `lang_gate_with_fontpack()` 紧跟本函数，
     *    发现 `!sdg_fontpack_is_loaded()` 且当前 zh 就把语言改成英文并落盘。
     *    ⇒ 本模块仍然不碰 NVS，策略留在应用层，分工没变。 */
    const char *lang = sdg_i18n_code();
    ESP_LOGI(TAG, "init: i18n lang='%s'，尝试加载语言包", lang ? lang : "(null)");
    return sdg_fontpack_load_lang(lang);
}

/* ===========================================================================
 * 清理
 * =========================================================================== */

esp_err_t sdg_fontpack_wipe(const char *lang)
{
    if (!lang || !lang[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    char dir[DIR_CAP];
    esp_err_t r = fp_dir(dir, sizeof(dir));
    if (r != ESP_OK) {
        return r;
    }
    if (s_loaded && strcmp(s_lang, lang) == 0) {
        ESP_LOGW(TAG, "语言 '%s' 正在使用中 —— 请先 sdg_fontpack_unload() 再 wipe", lang);
    }
    /* 直接按已知文件名删，不去遍历目录：本模块的文件名是**自己定的**，
     * 遍历反而会引出一个"目录里到底该有什么"的额外约定。
     * sizes 未知 ⇒ 用元信息拿；元信息也没了 ⇒ 兜底删常见字号。 */
    int sizes[SDG_FONTPACK_ENT_MAX];
    int ns = 0;
    fp_meta_t m;
    if (fp_meta_read(dir, lang, &m) == ESP_OK) {
        for (int i = 0; i < m.n; i++) {
            sizes[ns++] = m.ent[i].size;
        }
    }
    if (ns == 0) {
        static const int fallback[] = { 14, 16, 20, 22, 24, 12, 18, 28 };
        for (size_t i = 0; i < sizeof(fallback) / sizeof(fallback[0]) && ns < SDG_FONTPACK_ENT_MAX; i++) {
            sizes[ns++] = fallback[i];
        }
    }
    for (int i = 0; i < ns; i++) {
        char p[FILE_CAP];
        snprintf(p, sizeof(p), "%s/%s_%d.bin",     dir, lang, sizes[i]);
        unlink(p);
        snprintf(p, sizeof(p), "%s/%s_%d.bin.tmp", dir, lang, sizes[i]);
        unlink(p);
    }
    char p[FILE_CAP];
    snprintf(p, sizeof(p), "%s/%s.meta", dir, lang);
    unlink(p);
    snprintf(p, sizeof(p), "%s/%s.meta.tmp", dir, lang);
    unlink(p);
    ESP_LOGI(TAG, "wiped '%s' 的本地语言包", lang);
    return ESP_OK;
}

void sdg_fontpack_gc_tmp(void)
{
    char dir[DIR_CAP];
    if (fp_dir(dir, sizeof(dir)) != ESP_OK) {
        return;
    }
    /* 用 `readdir` 遍历：这里**必须**遍历（不知道残留文件名叫什么），
     * 与 wipe() 的"按已知名字删"是两种情形，不要合并。 */
    DIR *dp = opendir(dir);
    if (!dp) {
        return;
    }
    int removed = 0;
    struct dirent *e;
    while ((e = readdir(dp)) != NULL) {
        const size_t n = strlen(e->d_name);
        if (n > 4 && strcmp(e->d_name + n - 4, ".tmp") == 0) {
            char p[REC_CAP];
            snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
            if (unlink(p) == 0) {
                removed++;
                ESP_LOGI(TAG, "gc: 清掉孤儿临时文件 '%s'", e->d_name);
            }
        }
    }
    closedir(dp);
    if (removed > 0) {
        ESP_LOGW(TAG, "gc: 共清掉 %d 个孤儿 .tmp（上次写入被打断过）", removed);
    }
}

/* ===========================================================================
 * 诊断
 * =========================================================================== */

esp_err_t sdg_fontpack_dir(char *out, size_t out_len)
{
    if (!out || out_len < 16) {
        return ESP_ERR_INVALID_ARG;
    }
    return fp_dir(out, out_len);
}

sdg_fontpack_state_t sdg_fontpack_state(void)   { return s_state; }
int  sdg_fontpack_last_missing(void)            { return s_last_missing; }
const char *sdg_fontpack_loaded_lang(void)      { return s_lang; }
bool sdg_fontpack_is_loaded(void)               { return s_loaded; }

const char *sdg_fontpack_state_text(void)
{
    switch (s_state) {
    case SDG_FONTPACK_STATE_LOADED:        return "Language pack active";
    case SDG_FONTPACK_STATE_NOT_INSTALLED: return "Language pack not installed";
    case SDG_FONTPACK_STATE_CORRUPT:       return "Language pack damaged, reinstall";
    case SDG_FONTPACK_STATE_INCOMPLETE:    return "Language pack incomplete, reinstall";
    case SDG_FONTPACK_STATE_NO_MEM:        return "Not enough memory for language pack";
    case SDG_FONTPACK_STATE_IDLE:
    default:                               return "No language pack needed";
    }
}

void sdg_fontpack_dump_state(void)
{
    char dir[DIR_CAP];
    const esp_err_t dr = sdg_fontpack_dir(dir, sizeof(dir));
    ESP_LOGI(TAG, "state=%d '%s' loaded=%d lang='%s' missing=%d",
             (int)s_state, sdg_fontpack_state_text(), (int)s_loaded, s_lang, s_last_missing);
    ESP_LOGI(TAG, "i18n='%s' dir='%s'(%s) lv_fs=%c:'%s'",
             sdg_i18n_code(), dr == ESP_OK ? dir : "?", esp_err_to_name(dr),
             (char)CONFIG_LV_FS_STDIO_LETTER, CONFIG_LV_FS_STDIO_PATH);
    ESP_LOGI(TAG, "ui_font_14=%p ui_font_16=%p（montserrat=%p/%p）",
             (void *)sdg_ui_font_14, (void *)sdg_ui_font_16,
             (void *)&lv_font_montserrat_14, (void *)&cn_font_16);
    ESP_LOGI(TAG, "required N=%d hash=%08x lang=%s; PSRAM free=%u KB",
             (int)SDG_FONT_REQUIRED_N, (unsigned)SDG_FONT_REQUIRED_HASH, SDG_FONT_REQUIRED_LANG,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    /* 字形能力自检：直接回答"现在能不能画中文"。
     * 比上面那行读指针值直观得多 —— 排查"为什么屏上名字是英文"时一眼看出是
     * 「没装包」还是「装了包但这个字没有」。
     * 🔴 测试串用**字节数组**拼，**不要**写成 `"中文"` 字面量：那两个字会被
     *    tools/gen_fontpack.py 的字符集扫描收进**必需表 / 产包**
     *    （2026-10-06 踩过：探针文案把必需表从 269 顶到 283）。
     *    ASCII 那一侧写不写字面量都一样 —— filter_cps 只收 > 0x7F 的码点。 */
    static const char cjk_probe[] = {
        (char)0xE4, (char)0xB8, (char)0xAD,   /* U+4E2D '中' */
        (char)0xE6, (char)0x96, (char)0x87,   /* U+6587 '文' */
        0
    };
    ESP_LOGI(TAG, "renderable: \"ABC\"=%d U+4E2D/U+6587=%d（1=能画，0=会成方框）",
             (int)sdg_fontpack_text_renderable("ABC"),
             (int)sdg_fontpack_text_renderable(cjk_probe));
}

/* ===========================================================================
 * 「这段文本当前字体画得出来吗」—— 平台下发名字的**字形闸门**
 * =========================================================================== */

bool sdg_fontpack_text_renderable(const char *utf8)
{
    if (!utf8 || !utf8[0]) {
        return false;   /* "没有名字"不等于"能画" */
    }
    const size_t len = strlen(utf8);
    for (size_t i = 0; i < len; ) {
        uint32_t cp = 0;
        const int k = utf8_next(utf8 + i, len - i, &cp);
        if (k <= 0) {
            return false;   /* 非法 UTF-8：上屏必然不是原字 */
        }
        /* 🔴 与 fp_glyph_selfcheck() 同一条纪律：带上 is_placeholder。
         *    本工程的字体缺字时本身就返回 false（fmt_txt: `if(!gid) return false`）⇒
         *    只判返回值今天也对；加它是不赌这条实现细节，理由见 fp_glyph_selfcheck。
         *    （`d = { 0 }` 不可省：返回 false 时 dsc_out 根本不会被写。） */
        lv_font_glyph_dsc_t d = { 0 };
        const bool ok = lv_font_get_glyph_dsc(sdg_ui_font_16, &d, cp, 0);
        if (!ok || d.is_placeholder) {
            return false;
        }
        i += (size_t)k;
    }
    return true;
}
