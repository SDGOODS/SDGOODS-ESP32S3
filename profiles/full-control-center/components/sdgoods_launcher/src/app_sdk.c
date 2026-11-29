/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 平台层（BSP）· 应用 SDK（提供给上架 app 的极薄库）
 *
 * 实现 sdgoods_app_sdk.h：返回启动器 + appdata（高 16M 按 app_id 隔离）。
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS). SPDX-License-Identifier: Apache-2.0
 */

#include "sdgoods_app_sdk.h"
#include "sdgoods_launcher.h"
#include "sdgoods_launcher_int.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "esp_vfs_fat.h"
#include "wear_levelling.h"
#include "sdgoods_app_sdk.h"
#include "sdgoods_wifi.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "sdg_app_sdk";
static wl_handle_t s_wl = WL_INVALID_HANDLE;

/* ===================== appdata 挂载/卸载的并发纪律（2026-10-12 定案） =====================
 *
 * 【现象】软复位（`esp_restart()` / 控制台 'R'）之后**几乎必崩**，冷启动却看不出来：
 *     Guru Meditation Error: Core 0 panic'ed (Cache error)
 *     Dbus write to cache rejected, error address: 0x3c1483ac   ← 只读字面量 "appdata"
 *   8/8 轮 100% 复现，回溯每次完全一致（ELF SHA 已对齐）：
 *     wp_task → wp_load_slot → wp_read_file → fs_ready
 *     → sdgoods_appdata_mount (本文件 :74)
 *     → esp_vfs_fat_spiflash_mount_rw_wl → s_f_mount_rw → f_mount (ff.c:3699 `fs->pdrv = ...`)
 *
 * 【机理】两条 IDF 代码凑成一把枪 —— 我们只是扣了扳机：
 *   ① `esp_vfs_fat_register_cfg()`（vfs_fat.c:187-190）在 base_path **已注册**时
 *      直接 `return ESP_ERR_INVALID_STATE`，**根本没有给 `*out_fs` 赋值**；
 *   ② `esp_vfs_fat_spiflash_mount_internal()`（vfs_fat_spiflash.c:177-192）里
 *      `FATFS *fs;` 是**未初始化**的局部量，它把这个 INVALID_STATE 当成
 *      "没事，已经注册过了"吞掉，然后照样把 `fs` 递给 `f_mount()`。`f_mount`
 *      在"注册新 fs 对象"分支执行 `fs->pdrv = LD2PD(vol)` ⇒ 写进那个垃圾指针。
 *      实测垃圾值 = 栈上残留的 `partition_label`（= `SDGOODS_APPDATA_PART_LABEL`
 *      = "appdata"），所以崩点地址正好是那个只读字面量的首字节。
 *
 * 【触发条件】只要出现「**`/appdata` 已注册，但又有人去 mount 一次**」就中枪。
 *   我们原来的 `mount()` 是「先查 `s_wl` 再挂」的 check-then-act，两个任务同时进就重了。
 *   开机时那两位是：主任务的 `boot_check → 孤儿 appdata 清理` 与
 *   壁纸任务的 `wp_read_file → fs_ready`。
 *   🔴 真机判据（崩的那次 vs 不崩的两次，同一次抓包）：
 *     崩：孤儿清理在 t=2505 ms，壁纸还在 t=1705/2215/2665 连续加载槽位 ⇒ **两窗口重叠**；
 *     不崩：清理在 t=6576 / 6815 ms，壁纸 4186 / 4215 ms 就收工了 ⇒ 差 2.4 s，不重叠。
 *   ⇒ 而"重叠与否"只取决于**开机是否走快路径**：软复位没有 4.3 s 开机动画，
 *     `boot_check` 提前到 2.5 s 就撞上壁纸的读盘序列。这就是"平时冷启动看着没问题"的原因。
 *
 * 【不变式】修法只有一句：让下面这条永远成立 ——
 *      `s_wl != WL_INVALID_HANDLE`  ⟺  `/appdata` 已注册到 VFS
 *   ① **加互斥**：check-then-act 变原子，两个任务不可能同时进 `mount()`；
 *   ② **unmount 不再真卸**（见其函数体的长注释）。
 *   有了 ①，`s_wl == INVALID` 时 `/appdata` 必然未注册 ⇒ IDF 那边的注册一定成功
 *   ⇒ ① 那条 INVALID_STATE 永远走不到 ⇒ `fs` 永远是有效指针。
 *
 * ⚠️ 别再引入"卸载 → 再挂载"的来回：`s_wl` 是**单句柄 + 幂等**，`unmount()` 根本
 *    无法判断自己是不是最后一个用户（壁纸/devlink/pushstore 都是 mount 完就一直用），
 *    所以「借完就还」这个模式在本卷上**天生不安全**。要真卸必须先做引用计数，
 *    而那需要把所有消费者改成 acquire/release —— 不是本文件能单独完成的事。
 *
 * ⚠️ 锁必须**静态**（`xSemaphoreCreateMutexStatic`，配置见
 *    `CONFIG_FREERTOS_SUPPORT_STATIC_ALLOCATION=1`）：与 `sdgoods_cmd.c` 的
 *    `s_cmd_stack` 同一条理由 —— 本工程内部堆被切得很碎，静态量在 .bss 里不参与堆分配。
 */
static SemaphoreHandle_t s_appdata_mtx;
static StaticSemaphore_t s_appdata_mtx_buf;
static portMUX_TYPE      s_appdata_mtx_guard = portMUX_INITIALIZER_UNLOCKED;

/** 惰性建锁。临界区里只做「判空 + 指针赋值 + 静态创建」，全都不阻塞。 */
static SemaphoreHandle_t appdata_mtx(void)
{
    if (s_appdata_mtx) {
        return s_appdata_mtx;
    }
    portENTER_CRITICAL(&s_appdata_mtx_guard);
    if (!s_appdata_mtx) {
        s_appdata_mtx = xSemaphoreCreateMutexStatic(&s_appdata_mtx_buf);
    }
    portEXIT_CRITICAL(&s_appdata_mtx_guard);
    return s_appdata_mtx;
}

/* ★ 编译期红线：appdata 的目录名必然超 FAT 的 8.3 短名限制。
 *
 * `sdgoods_appdata_begin()` 要建 /appdata/<app_id>/，而 app_id = esp_app_desc_t.project_name
 * （最长 32 字符，本工程即 "SDGOODS_EBADGE" 14 字符）。IDF 默认不开长文件名
 * （CONFIG_FATFS_LFN_NONE=y）时 f_mkdir 返回 FR_INVALID_NAME ⇒ VFS 报 EINVAL(22)
 * ⇒ 目录建不出来 ⇒ **app 的持久化数据静默落空**，而且只有 ≤8 字符的 app_id 看着正常，
 * 用短名字的示例去验证会「通过」，极难发现（2026-09-19 真机抓到）。
 * 修法：工程 sdkconfig **与** sdkconfig.defaults 都设 CONFIG_FATFS_LFN_HEAP=y。 */
#if defined(CONFIG_FATFS_LFN_NONE)
#warning "CONFIG_FATFS_LFN_NONE=y: appdata/<app_id> 目录建不出来（app_id 通常 > 8 字符）。请在 sdkconfig 与 sdkconfig.defaults 里设 CONFIG_FATFS_LFN_HEAP=y（见 docs/BUILD.md §2.1）。"
#endif

esp_err_t sdgoods_return_to_launcher(void)
{
    /* 直接复用启动器的「回 factory 并重启」逻辑（设计稿 §3）。
     * ⚠️ 模式闸门在 sdgoods_launcher_launch_slot(-1) 里：非「被启动器管理的 app」
     *    （单应用固件 / 启动器宿主）会拿到 ESP_ERR_INVALID_STATE，**不重启**。 */
    return sdgoods_launcher_return_to_launcher();
}

bool sdgoods_appdata_available(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                    ESP_PARTITION_SUBTYPE_DATA_FAT,
                                    SDGOODS_APPDATA_PART_LABEL) != NULL;
}

/** 真正的挂载体。**调用者必须已持有 `appdata_mtx()`**（见上方并发纪律）。 */
static esp_err_t appdata_mount_locked(void)
{
    if (s_wl != WL_INVALID_HANDLE) {
        return ESP_OK;   /* 已挂载，幂等 */
    }
    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT,
                                 SDGOODS_APPDATA_PART_LABEL);
    if (!part) {
        ESP_LOGE(TAG, "appdata partition '%s' (data/fat) not found",
                 SDGOODS_APPDATA_PART_LABEL);
        return ESP_ERR_NOT_FOUND;
    }
    esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = true,   /* 首次上电为空分区，格式化即可 */
        .max_files = 8,
        .allocation_unit_size = 4096,
    };
    wl_handle_t wl = WL_INVALID_HANDLE;
    esp_err_t r = esp_vfs_fat_spiflash_mount_rw_wl(SDGOODS_APPDATA_BASE_PATH,
                                                   SDGOODS_APPDATA_PART_LABEL, &cfg, &wl);
    if (r != ESP_OK) {
        /* IDF 的 `fail:` 标号自己会 `esp_vfs_fat_unregister_path()` ⇒ 状态仍一致，
         * 下次重试是安全的（互斥保证了不会有第二个 mount 同时进场）。 */
        return r;
    }
    s_wl = wl;
    return ESP_OK;
}

esp_err_t sdgoods_appdata_mount(void)
{
    SemaphoreHandle_t m = appdata_mtx();
    if (!m) {
        return appdata_mount_locked();   /* 建锁失败：退化成原行为（理论上到不了） */
    }
    xSemaphoreTake(m, portMAX_DELAY);
    const esp_err_t r = appdata_mount_locked();
    xSemaphoreGive(m);
    return r;
}

void sdgoods_appdata_unmount(void)
{
    /* 🔴 故意**不真卸** —— 理由见本文件顶部「appdata 挂载/卸载的并发纪律」。
     *
     * 两条，都是这次真机量出来的：
     *  ① 语义上「借完就还」在本卷**不成立**：`s_wl` 是单句柄、`mount()` 又幂等，
     *     卸载方**无法知道还有没有别人在用**（壁纸 / devlink / pushstore 都是
     *     mount 完就一直读写）。真卸就等于把卷从别人脚下抽走。
     *  ② 真卸**不可靠**：`esp_vfs_fat_spiflash_unmount_rw_wl()` 在"分区没注册"时
     *     会提前 `return ESP_ERR_INVALID_STATE` **什么都不做**（vfs_fat_spiflash.c:229-236），
     *     也可能在"VFS 已注销、wl_unmount 失败"时返回非 OK。两种情况下调用方若照旧
     *     清 `s_wl`，就造出「`s_wl` 无效但 `/appdata` 仍注册」⇒ 下一次 `mount()`
     *     必中 IDF 那条未初始化的 `fs`（= 本次崩溃）。**这是一条不依赖竞态的必崩路径。**
     *
     * 代价：FATFS/VFS 常驻（一个 ctx + 8 个 FIL 槽，几百字节堆）。而启动器本来
     * **每次开机都要用** `/appdata`（壁纸、Wi-Fi 凭据、push 列表、语言包），
     * 所以"省下这次挂载"没有任何实际收益。
     *
     * ⚠️ 将来真要支持"用完就卸"，必须先把**所有**消费者改成 acquire/release 引用计数，
     *    并且只在计数归零且卸载**确认成功**时才清 `s_wl` —— 不能只改本函数。
     */
    static bool noted;
    if (!noted) {
        noted = true;
        ESP_LOGI(TAG, "unmount('/appdata') 按设计忽略（改为常驻挂载）——理由见 app_sdk.c 顶部注释");
    }
}

esp_err_t sdgoods_appdata_path_for(const char *app_id, char *out, size_t out_len)
{
    if (!app_id || !app_id[0] || !out || out_len < 16) {
        return ESP_ERR_INVALID_ARG;
    }
    int n = snprintf(out, out_len, "%s/%s", SDGOODS_APPDATA_BASE_PATH, app_id);
    if (n < 0 || (size_t)n >= out_len) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

esp_err_t sdgoods_appdata_begin(const char *app_id, char *out, size_t out_len)
{
    esp_err_t r = sdgoods_appdata_mount();
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "appdata unavailable (%s) -> caller must fall back to NVS",
                 esp_err_to_name(r));
        return r;
    }
    r = sdgoods_appdata_path_for(app_id, out, out_len);
    if (r != ESP_OK) {
        return r;
    }
    if (mkdir(out, 0777) != 0 && errno != EEXIST) {
        int e = errno;
        ESP_LOGE(TAG, "mkdir('%s') failed: errno=%d", out, e);
        /* EINVAL(22) 几乎总是同一个原因：FAT 没开长文件名，而 app_id > 8 字符。
         * 直接把修法写进日志，省掉一轮「errno=22 是什么意思」的排查。 */
        if (e == EINVAL) {
            ESP_LOGE(TAG, "  ↳ EINVAL 多半是 FAT 未开长文件名：app_id '%s' 超过 8.3 短名限制。",
                     app_id);
            ESP_LOGE(TAG, "    请设 CONFIG_FATFS_LFN_HEAP=y（sdkconfig 与 sdkconfig.defaults 都要改）"
                          "，见 docs/BUILD.md §2.1");
        }
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "appdata ready for '%s': %s", app_id, out);
    return ESP_OK;
}

/* ============================================================================
 * 🔴 开发底线（2026-09-27 用户定）：**所有应用数据只许存在高 16M 的 appdata 分区**，
 *    即 /appdata/ 下 —— 分区表 `appdata, data, fat, 0x1000000, 0x1000000`。
 *    它平台刷机绝不会碰，且按 app_id 隔离、卸载即回收；NVS（24KB）只放设备级小设置
 *    （音量/亮度/语言/跳过开机动画），**绝不用来存业务数据**（写坏了会拖垮整机启动）。
 *    唯一允许退 NVS 的情形：本固件分区表里压根没有 appdata（单应用精简分区表）——
 *    此时 sdgoods_appdata_mount() 返回 ESP_ERR_NOT_FOUND，属于**正常返回值**，
 *    代码必须能跑通第二条路（见 sdgoods_app_sdk.h 顶部注释）。
 *
 * 下面这组 Wi-Fi 凭据存取就是这套策略的**示范实现**，「已保存网络」也走它。
 * ========================================================================== */

/* 🔴 目录名走 sdgoods_launcher_int.h 的宏，**不要在这里写死 "wifi"**：
 *    启动器的孤儿 appdata 清理按「目录名对不上任何已装 app_id 就删」判孤儿，
 *    必须靠同一份名字把 /appdata/wifi 豁免掉（否则每次开机删凭据）。 */
#define WIFI_DIR_PATH   SDGOODS_APPDATA_BASE_PATH "/" SDGOODS_APPDATA_PLATFORM_DIR_WIFI
#define WIFI_CRED_PATH  WIFI_DIR_PATH "/cred.cfg"   /* 目录 /appdata 已由分区表保证存在 */

/* 🔴 确保 /appdata/wifi/ 存在：**每个打开 wi-fi 目录下文件的入口都要先调它**。
 * 为什么必须有这一步（2026-09-27 发现）：挂载点是 /appdata（FAT 根），而 /appdata/wifi
 * 是个**子目录**，分区刚格式化时它并不存在；FatFs 的 fopen("/appdata/wifi/cred.cfg","w")
 * 遇到缺失目录**不会建目录**，直接返回 FR_NO_PATH ⇒ 凭据静默存不下，
 * 屏上一切正常、只在串口留一句 "fopen(...) failed"，极难察觉。
 * mkdir 在目录已存在时返回 FR_EXIST（VFS 映射为 EEXIST），按成功处理。 */
static void wifi_dir_ensure(void)
{
    if (mkdir(WIFI_DIR_PATH, 0777) != 0 && errno != EEXIST) {
        ESP_LOGW(TAG, "mkdir('%s') failed: errno=%d", WIFI_DIR_PATH, errno);
    }
}

/* ============================================================================
 * 多 SSID 密码库：/appdata/wifi/nets.cfg（分工见 sdgoods_app_sdk.h）
 *
 * 为什么不能只用 cred.cfg（2026-09-28 用户第 15 条）：
 *   「wifi 连接 ssid a，然后再连接 ssid b，然后再点击 ssid a 进去应该可以看到之前
 *     输入的密码，然后点 ok 又可以连接 ssid a」
 *   cred.cfg 只有**一条**，连完 b 之后盘上就是 b 的密码 ⇒ 再点 a 时查不到 ⇒ 只能重输。
 *   ⇒ 必须按 ssid **分条记**，这正是本文件的作用。
 *
 * 不变量：写入端只有 sdgoods_appdata_wifi_net_save()（由 cred_save 间接调用，
 * 单一调用点保证两条记录永远同步）；读取端 net_load() **每次扫文件、不缓存** ⇒
 * 不会出现「内存记着、盘上其实没有」的不一致。
 * ========================================================================== */
#define WIFI_NETS_PATH  WIFI_DIR_PATH "/nets.cfg"

/* 一条记录（ssid + 密码）。 */
typedef struct {
    char ssid[SDGOODS_WIFI_NAME_MAX + 1];
    char pass[SDGOODS_WIFI_PASS_MAX + 1];
} wifi_net_t;

/* 把一行 "key=value" 拆开：原地把 '=' 写成 '\0'，返回 key，*val 指向值。
 * 🔴 值必须**截断在行尾**（在第一个 \r / \n 处写 '\0'），不能写成
 *    `while (*val == '\n' || *val == '\r') val++;` —— 那是在跳**行首**字符、
 *    一次都进不去（`fgets("ssid=S26U\n")` 后 val 已指向 'S'）⇒ 读出的 ssid 带 \n。
 *    2026-09-27 就是这个写法让「记住的密码永远匹配不上」，详见 cred_load 里那段注释。
 *    顺手去掉行尾的空格 / 制表。 */
static char *split_kv(char *line, char **val)
{
    char *eq = strchr(line, '=');
    if (!eq) {
        return NULL;
    }
    *eq = '\0';
    char *v = eq + 1;
    char *eol = strpbrk(v, "\r\n");
    if (eol) {
        *eol = '\0';
    }
    size_t n = strlen(v);
    while (n > 0 && (v[n - 1] == ' ' || v[n - 1] == '\t')) {
        v[--n] = '\0';
    }
    *val = v;
    return line;
}

/* 读全部记录进 out（最多 max 条），返回条数。文件不存在 ⇒ 返回 0（不是错误）。
 * 规则：新记录追加在末尾；同名 ssid 后者覆盖前者（就地更新，不占新槽）；
 *       超过 max 条时淘汰**最前**（最旧）那条 —— 与 net_save 的落盘顺序保持一致。 */
static int nets_read_all(wifi_net_t *out, int max)
{
    FILE *f = fopen(WIFI_NETS_PATH, "r");
    if (!f) {
        return 0;
    }
    int  n   = 0;
    int  cur = -1;                 /* 正在填的那条；-1 = 还没遇到 ssid= 行 */
    char line[160];
    while (fgets(line, sizeof(line), f)) {
        char *val = NULL;
        char *key = split_kv(line, &val);
        if (!key) {
            continue;
        }
        if (strcmp(key, "ssid") == 0) {
            cur = -1;              /* 新 ssid 行：上一条的 pass 行已经过去了 */
            if (!val[0]) {
                continue;          /* 空 ssid 行不算一条记录 */
            }
            int idx = -1;
            for (int i = 0; i < n; i++) {
                if (strcmp(out[i].ssid, val) == 0) {
                    idx = i;       /* 同名 ⇒ 就地更新 */
                    break;
                }
            }
            if (idx < 0) {
                if (n >= max) {
                    memmove(&out[0], &out[1], sizeof(out[0]) * (size_t)(max - 1));
                    idx = max - 1; /* 淘汰最旧，新的落在末尾 */
                } else {
                    idx = n++;
                }
            }
            strncpy(out[idx].ssid, val, sizeof(out[idx].ssid) - 1);
            out[idx].ssid[sizeof(out[idx].ssid) - 1] = '\0';
            out[idx].pass[0] = '\0';
            cur = idx;
        } else if (strcmp(key, "pass") == 0 && cur >= 0) {
            strncpy(out[cur].pass, val, sizeof(out[cur].pass) - 1);
            out[cur].pass[sizeof(out[cur].pass) - 1] = '\0';
        }
    }
    fclose(f);
    return n;
}

/* 一次性迁移：cred.cfg → nets.cfg（老设备第一次用到本库时）。
 * 🔴 为什么必须做：cred.cfg（「上一次连上的那条」）本来就在盘上，而 nets.cfg 是
 *    2026-09-28 才引入的库 ⇒ 已经连过网络的设备升级到本版后，若不做这步，用户点那个
 *    网络会看到**空的**密码框（明明「记得」，却要他重输一遍）——与第 15 条的语义冲突。
 * 触发条件 = **nets.cfg 不存在**（用 fopen 判存在性）：
 *    · 只在库文件不存在时做 ⇒ 用户删掉某条 / 清空整个库之后不会被这条逻辑复活；
 *    · 搬运走 sdgoods_appdata_wifi_net_save()，与「手动连成功后入库」完全同一条写入口。
 * 幂等：文件一旦建出来，以后每次调用都在第一步返回（s_nets_migrated 只是省一次 fopen）。 */
static bool s_nets_migrated = false;

static void nets_migrate_once(void)
{
    if (s_nets_migrated) {
        return;
    }
    s_nets_migrated = true;        /* 只试一次：没得搬也不每次重试 */
    FILE *f = fopen(WIFI_NETS_PATH, "r");
    if (f) {
        fclose(f);
        return;                    /* 库已存在 ⇒ 不动它 */
    }
    char ssid[SDGOODS_WIFI_NAME_MAX + 1];
    char pass[SDGOODS_WIFI_PASS_MAX + 1];
    ssid[0] = '\0';
    pass[0] = '\0';
    if (!sdgoods_appdata_wifi_cred_load(ssid, sizeof(ssid), pass, sizeof(pass)) || !ssid[0]) {
        return;                    /* 从没连过任何网络 ⇒ 没什么可搬的 */
    }
    if (!pass[0]) {
        /* 开放网络：没有密码可记（点它也不会进密码页，见 tap_wifi_row_impl 的 secure 分支）
         * ⇒ 不往库里塞一条空密码记录，免得屏上多一把查不到东西的钥匙。 */
        ESP_LOGI(TAG, "wifi net: '%s' is open -> nothing to migrate", ssid);
        return;
    }
    ESP_LOGI(TAG, "wifi net: migrate '%s' from cred.cfg into nets.cfg (pass len=%u)",
             ssid, (unsigned)strlen(pass));
    sdgoods_appdata_wifi_net_save(ssid, pass);
}

bool sdgoods_appdata_wifi_net_forget_all(void)
{
    if (sdgoods_appdata_mount() != ESP_OK) {
        ESP_LOGW(TAG, "nets forget: appdata unavailable");
        return false;
    }
    if (remove(WIFI_NETS_PATH) != 0) {
        ESP_LOGW(TAG, "nets forget: remove('%s') failed (errno=%d)", WIFI_NETS_PATH, errno);
        return false;
    }
    /* 🔴 必须把迁移闩锁复位：否则「清空」之后 nets_migrate_once() 因为已经跑过而不再执行，
     *    上面头文件里承诺的「删掉后会从 cred.cfg 重新迁回那一条」就是假的（要等重启才生效）。 */
    s_nets_migrated = false;
    ESP_LOGI(TAG, "nets forget: '%s' removed (next use re-migrates cred.cfg)", WIFI_NETS_PATH);
    return true;
}

bool sdgoods_appdata_wifi_net_save(const char *ssid, const char *pass)
{
    if (!ssid || !*ssid) {
        return false;
    }
    if (sdgoods_appdata_mount() != ESP_OK) {
        ESP_LOGW(TAG, "appdata unavailable -> network NOT remembered (底线：不落 NVS)");
        return false;
    }
    wifi_dir_ensure();             /* 子目录不存在 ⇒ fopen 必失败（见 wifi_dir_ensure 说明） */

    /* ⚠️ 这份暂存区是 static（8×104 ≈ 832B BSS）⇒ **本函数不能被两个任务并发进入**。
     *    当前调用链只有一条：sdgoods_appdata_wifi_cred_save() ← wifi_connect_task()。
     *    以后若要在 LVGL 线程也调它，先加锁或改成栈上（连接任务栈只有 4KB，别乱加）。
     * 🔴 net_load() **不用**它（逐行扫文件、零缓冲）⇒「连接任务写 + LVGL 线程读」
     *    不会踩同一块内存；最坏是读到半新半旧的文件 ⇒ 这次查不到（弹空框），下次就对。 */
    static wifi_net_t nets[SDGOODS_WIFI_NET_MAX];
    int n = nets_read_all(nets, SDGOODS_WIFI_NET_MAX);

    int idx = -1;
    for (int i = 0; i < n; i++) {
        if (strcmp(nets[i].ssid, ssid) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (n >= SDGOODS_WIFI_NET_MAX) {
            memmove(&nets[0], &nets[1], sizeof(nets[0]) * (size_t)(SDGOODS_WIFI_NET_MAX - 1));
            idx = SDGOODS_WIFI_NET_MAX - 1;
            ESP_LOGI(TAG, "wifi nets full -> drop oldest, keep '%s'", ssid);
        } else {
            idx = n++;
        }
        ESP_LOGI(TAG, "wifi net: remember '%s' (slot %d/%d)", ssid, idx + 1, SDGOODS_WIFI_NET_MAX);
    } else {
        ESP_LOGI(TAG, "wifi net: update password for '%s' (slot %d)", ssid, idx + 1);
    }
    strncpy(nets[idx].ssid, ssid, sizeof(nets[idx].ssid) - 1);
    nets[idx].ssid[sizeof(nets[idx].ssid) - 1] = '\0';
    strncpy(nets[idx].pass, pass ? pass : "", sizeof(nets[idx].pass) - 1);
    nets[idx].pass[sizeof(nets[idx].pass) - 1] = '\0';

    /* 整份重写：库最多 8 条、每条 ≤ 100B，总不到 1KB —— 代价可忽略，
     * 换来的是「就地更新 + 淘汰」一次做完，不必折腾临时文件与 rename。 */
    FILE *f = fopen(WIFI_NETS_PATH, "w");
    if (!f) {
        ESP_LOGW(TAG, "fopen('%s','w') failed", WIFI_NETS_PATH);
        return false;
    }
    for (int i = 0; i < n; i++) {
        fprintf(f, "ssid=%s\npass=%s\n", nets[i].ssid, nets[i].pass);
    }
    fclose(f);
    ESP_LOGI(TAG, "wifi nets saved: %d entr%s", n, n == 1 ? "y" : "ies");
    return true;
}

bool sdgoods_appdata_wifi_net_load(const char *ssid, char *pass, size_t pass_len)
{
    if (pass && pass_len) {
        pass[0] = '\0';
    }
    if (!ssid || !*ssid || !pass || pass_len == 0) {
        return false;
    }
    if (sdgoods_appdata_mount() != ESP_OK) {
        return false;
    }
    nets_migrate_once();           /* 老设备的 cred.cfg → nets.cfg（见其说明），必须在 fopen 之前 */
    FILE *f = fopen(WIFI_NETS_PATH, "r");
    if (!f) {
        return false;
    }
    char line[160];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        char *val = NULL;
        char *key = split_kv(line, &val);
        if (!key) {
            continue;
        }
        if (strcmp(key, "ssid") == 0) {
            found = (strcmp(val, ssid) == 0);   /* 换到下一条 ⇒ 命中状态一并重置 */
        } else if (strcmp(key, "pass") == 0 && found) {
            strncpy(pass, val, pass_len - 1);
            pass[pass_len - 1] = '\0';
            break;                              /* 命中的那条读全了，不必再扫 */
        }
    }
    fclose(f);
    if (found) {
        /* ⚠️ 只打长度、不打明文：串口日志经常被贴进 issue / 聊天记录。 */
        ESP_LOGI(TAG, "wifi net '%s': saved password found (len=%u)", ssid, (unsigned)strlen(pass));
    }
    return found;
}

int sdgoods_appdata_wifi_net_dump(void)
{
    if (sdgoods_appdata_mount() != ESP_OK) {
        ESP_LOGW(TAG, "nets dump: appdata unavailable");
        return 0;
    }
    static wifi_net_t nets[SDGOODS_WIFI_NET_MAX];   /* 与 net_save 那份是两个独立变量 */
    nets_migrate_once();           /* 老设备的 cred.cfg → nets.cfg（见其说明） */
    int n = nets_read_all(nets, SDGOODS_WIFI_NET_MAX);
    ESP_LOGI(TAG, "nets dump: %d entr%s in %s", n, n == 1 ? "y" : "ies", WIFI_NETS_PATH);
    for (int i = 0; i < n; i++) {
        ESP_LOGI(TAG, "  [%d] ssid='%s' (pass len=%u)", i, nets[i].ssid,
                 (unsigned)strlen(nets[i].pass));
    }
    return n;
}

int sdgoods_appdata_wifi_net_list(char ssids[][SDGOODS_WIFI_NAME_MAX + 1], int max)
{
    if (!ssids || max <= 0) {
        return 0;
    }
    for (int i = 0; i < max; i++) {
        ssids[i][0] = '\0';
    }
    if (sdgoods_appdata_mount() != ESP_OK) {
        return 0;
    }
    /* 🔴 必须在 fopen 之前：本函数是网络页「进页」时第一件跑的事（画钥匙前的清单），
     *    迁移放这里 ⇒ 升级后第一次进页就能看到那个网络带钥匙。 */
    nets_migrate_once();
    FILE *f = fopen(WIFI_NETS_PATH, "r");
    if (!f) {
        return 0;               /* 没这个文件 = 一个网络都没存过，不是错误 */
    }
    /* 🔴 只收 `ssid=` 行、不收 `pass=` ⇒ **不需要任何大缓冲**（一个 160B 的行缓冲足够），
     *    所以这里没有 net_save 那种 static 暂存区的并发顾虑。 */
    int  n = 0;
    char line[160];
    while (n < max && fgets(line, sizeof(line), f)) {
        char *val = NULL;
        char *key = split_kv(line, &val);
        if (!key || strcmp(key, "ssid") != 0 || !val[0]) {
            continue;
        }
        bool dup = false;
        for (int i = 0; i < n; i++) {
            if (strcmp(ssids[i], val) == 0) {
                dup = true;     /* 手工改过的文件可能有重复行，同一 ssid 只回一条 */
                break;
            }
        }
        if (dup) {
            continue;
        }
        strncpy(ssids[n], val, SDGOODS_WIFI_NAME_MAX);
        ssids[n][SDGOODS_WIFI_NAME_MAX] = '\0';
        n++;
    }
    fclose(f);
    return n;
}

bool sdgoods_appdata_wifi_cred_save(const char *ssid, const char *pass)
{
    if (!ssid || !*ssid) {
        return false;
    }
    if (sdgoods_appdata_mount() != ESP_OK) {
        ESP_LOGW(TAG, "appdata unavailable -> wifi cred NOT saved (底线：不落 NVS)");
        return false;
    }
    wifi_dir_ensure();
    FILE *f = fopen(WIFI_CRED_PATH, "w");
    if (!f) {
        ESP_LOGW(TAG, "fopen('%s') failed", WIFI_CRED_PATH);
        return false;
    }
    fprintf(f, "ssid=%s\npass=%s\n", ssid, pass ? pass : "");
    fclose(f);
    ESP_LOGI(TAG, "wifi cred saved to appdata: %s", ssid);
    /* 🔴 顺带并入「多 SSID 密码库」（nets.cfg）—— 用户 2026-09-28 第 15 条要求
     *    「连 a → 连 b → 再点 a 还能看到 a 的密码」，而 cred.cfg 只留得下**一条**。
     *    放在这里而不是让调用方分别调两个函数：单一调用点才能保证「记住上次」与
     *    「记住这个网络」永远同步，将来新增连接路径也不会只写一半。 */
    sdgoods_appdata_wifi_net_save(ssid, pass ? pass : "");
    return true;
}

bool sdgoods_appdata_wifi_cred_load(char *ssid, size_t ssid_len,
                                    char *pass, size_t pass_len)
{
    if (ssid) {
        ssid[0] = '\0';
    }
    if (pass) {
        pass[0] = '\0';
    }
    if (!ssid || !pass || ssid_len == 0 || pass_len == 0) {
        return false;
    }
    if (sdgoods_appdata_mount() != ESP_OK) {
        return false;
    }
    /* 目录不存在时就当「没有存过」返回，不必先 mkdir（读路径不该有副作用）。 */
    FILE *f = fopen(WIFI_CRED_PATH, "r");
    if (!f) {
        return false;
    }
    char line[128];
    bool got = false;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        const char *key = line;
        char *val = eq + 1;
        /* 🔴🔴 **必须「截断」在行尾，不能「跳过」行首的 \r\n**（2026-09-27 真机抓到）：
         *   文件是 `ssid=S26U\n`，val 指向 'S' —— 旧代码那个
         *   `while (*val == '\n' || *val == '\r') val++;`（注释写「去掉行尾」）**一次都不进**，
         *   于是读出来的 ssid = **"S26U\n"**。带来两个必然后果：
         *     ① `sdgoods_wifi_connect("S26U\n", pass)` 找不到 AP ⇒ `disconnected
         *        (reason=201 = NO_AP_FOUND)` ⇒ 「关开 wifi 自动连回来」永远失败；
         *     ② 行点按的判定是 `strcmp(load 出来的 ssid, 扫描到的 ssid) == 0` ⇒
         *        "S26U\n" != "S26U" 永不成立 ⇒ **每次都判「没记住过」⇒ 又弹键盘要密码**。
         *        ——用户第 12 条反馈「关了 wifi 再打开，之前连接的 ssid 又要重新输入密码」
         *        的真根因就是这一行（与「开机被孤儿清理删掉」是两个独立原因，都要修）。
         *   ⇒ 正确写法：在第一个 \r / \n 处**写 '\0'**，并顺手去掉行尾空格/制表。 */
        char *eol = strpbrk(val, "\r\n");
        if (eol) {
            *eol = '\0';
        }
        size_t vlen = strlen(val);
        while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) {
            val[--vlen] = '\0';
        }
        if (strcmp(key, "ssid") == 0) {
            strncpy(ssid, val, ssid_len - 1);
            ssid[ssid_len - 1] = '\0';
        } else if (strcmp(key, "pass") == 0) {
            strncpy(pass, val, pass_len - 1);
            pass[pass_len - 1] = '\0';
        }
    }
    fclose(f);
    got = (ssid[0] != '\0');
    if (got) {
        /* ⚠️ 日志里把 ssid 放在**单引号中间**并补一句长度：以后再有「读出来带脏字符」
         *    的问题，一眼能看出（旧版打印成 `'S26U` 后面直接换行 = 尾部有 \n 的铁证）。 */
        ESP_LOGI(TAG, "wifi cred loaded from appdata: ssid='%s' (len=%u)", ssid,
                 (unsigned)strlen(ssid));
    }
    return got;
}

void sdgoods_appdata_wifi_cred_clear(void)
{
    if (sdgoods_appdata_mount() != ESP_OK) {
        return;
    }
    remove(WIFI_CRED_PATH);
    ESP_LOGI(TAG, "wifi cred cleared");
}

/* ---- Wi-Fi 总开关的状态（控制中心网络页的拨动开关） ------------------------
 * 与凭据**同一个目录**、同一套开发底线（只落 appdata，绝不写 NVS）。
 * 为什么单独一个文件而不是塞进 cred.cfg：语义不同、生命周期也不同 ——
 *   关掉开关**不清凭据**（下次开机打开还会连回来），所以两者不能共用一个文件。 */
#define WIFI_ON_PATH  WIFI_DIR_PATH "/on.cfg"

bool sdgoods_appdata_wifi_enabled_save(bool on)
{
    if (sdgoods_appdata_mount() != ESP_OK) {
        ESP_LOGW(TAG, "appdata unavailable -> wifi switch state NOT saved (底线：不落 NVS)");
        return false;
    }
    wifi_dir_ensure();             /* ⚠️ 同上：子目录不建，fopen 必然失败 */
    FILE *f = fopen(WIFI_ON_PATH, "w");
    if (!f) {
        ESP_LOGW(TAG, "fopen('%s') failed", WIFI_ON_PATH);
        return false;
    }
    fprintf(f, "on=%d\n", on ? 1 : 0);
    fclose(f);
    ESP_LOGI(TAG, "wifi switch saved to appdata: on=%d", on ? 1 : 0);
    return true;
}

bool sdgoods_appdata_wifi_enabled_load(void)
{
    /* 🔴 用户 2026-09-27 口径：「默认 wifi 是关闭的」⇒ **读不到状态一律按「关」**。
     *   · 文件不存在（首次开机 / 恢复出厂 / 老固件升上来）⇒ 关；
     *   · 文件坏了（内容不是 `on=N`）⇒ 关；
     *   · appdata 挂不上（单应用精简分区表，状态存不下来）⇒ 关。
     *   配套的界面口径（同日第 13 条）：关着的时候整页只有一枚**屏内正中**的 OFF 开关、
     *   不显示任何文案 ⇒ 首次开机看到的就是那个干净画面。
     *   ⚠️ 「默认关」不等于「锁死」：开关随时能在控制中心网络页里打开，只是**存不下来**
     *      时会下次开机回到「关」。所以这里不再需要旧版「宁可返回 true」的顾虑
     *      （旧版怕的是读不到状态就把 Wi-Fi 永久锁死 —— 那种担心来自「默认开」的前提）。 */
    if (sdgoods_appdata_mount() != ESP_OK) {
        ESP_LOGW(TAG, "wifi switch: appdata unavailable -> default OFF (state won't persist)");
        return false;
    }
    FILE *f = fopen(WIFI_ON_PATH, "r");
    if (!f) {
        ESP_LOGI(TAG, "wifi switch: no on.cfg -> default OFF");
        return false;
    }
    int on = 1;
    if (fscanf(f, "on=%d", &on) != 1) {
        fclose(f);                 /* ⚠️ 提前返回前必须关文件，否则每进一次网络页漏一个句柄 */
        ESP_LOGW(TAG, "wifi switch: on.cfg unreadable -> default OFF");
        return false;
    }
    fclose(f);
    return on != 0;
}

/* 给 sdgoods_wifi_autoconnect() 用的凭据回调（签名见 sdgoods_wifi.h）。
 * 🔴 注意：autoconnect 跑在它自己那个低优先级任务里（不是 LVGL 线程），
 *    而 FAT 读写与 LVGL 无耦合，所以这里直接同步读盘是安全的。
 * 🔴 顺带在这里做**开关门控**：开关关着 ⇒ 返回 false ⇒ autoconnect 什么都不做。
 *    这样「开关对开机自动重连生效」不需要动平台层 sdgoods_wifi.c（那层不决定存哪、
 *    也不该知道有个开关），改动面最小。 */
bool sdgoods_wifi_cred_cb(char ssid[SDGOODS_WIFI_NAME_MAX + 1],
                          char pass[SDGOODS_WIFI_PASS_MAX + 1])
{
    if (!sdgoods_appdata_wifi_enabled_load()) {
        ESP_LOGI(TAG, "wifi switch is OFF -> autoconnect skipped");
        return false;
    }
    return sdgoods_appdata_wifi_cred_load(ssid, SDGOODS_WIFI_NAME_MAX + 1,
                                          pass, SDGOODS_WIFI_PASS_MAX + 1);
}

/* 给 sdgoods_wifi_set_creds_cb() 用的**多网**凭据回调（签名见 sdgoods_wifi.h）。
 *
 * 2026-10-01 用户口径：「wifi 可以尝试扫描有密码的 ssid 进行连接，第一个扫描的应该是
 *   上一次连接过的，如果第一个 ssid 不存在，就再尝试其他连接过并且有密码的 ssid」
 * ⇒ 平台层负责「扫一次 + 排序 + 逐个试」，这里只负责**把顺序给对**：
 *     第 0 条 = cred.cfg 那条（**上一次真正连上的**，权威）；
 *     其后的 = nets.cfg 里记住过的其它网络（它才是多网密码库，cred.cfg 只留一条）。
 *
 * 🔴 密码来源要分开取：第 0 条用 cred.cfg 的那份（用户可能刚改过密码，nets.cfg 里那条
 *    是"上一次保存的"；而 cred.cfg 由同一次连接写，两者通常一致，但**权威**是 cred.cfg）；
 *    其余只能从 nets.cfg 逐条查（那是它们唯一的存放处）。
 * 🔴 开关门控照旧放在这里：开关关着 ⇒ 返回 0 ⇒ 平台层什么都不做（那层不该知道有开关）。 */
int sdgoods_wifi_creds_cb(char ssids[][SDGOODS_WIFI_NAME_MAX + 1],
                          char passes[][SDGOODS_WIFI_PASS_MAX + 1], int max)
{
    if (!ssids || !passes || max <= 0) {
        return 0;
    }
    if (!sdgoods_appdata_wifi_enabled_load()) {
        ESP_LOGI(TAG, "wifi switch is OFF -> autoconnect skipped");
        return 0;
    }
    if (max > SDGOODS_WIFI_NET_MAX) {
        max = SDGOODS_WIFI_NET_MAX;
    }

    char last[SDGOODS_WIFI_NAME_MAX + 1];
    char lastpass[SDGOODS_WIFI_PASS_MAX + 1];
    last[0] = '\0';
    lastpass[0] = '\0';
    const bool has_last = sdgoods_appdata_wifi_cred_load(last, sizeof(last),
                                                         lastpass, sizeof(lastpass))
                          && last[0] != '\0';

    char ns[SDGOODS_WIFI_NET_MAX][SDGOODS_WIFI_NAME_MAX + 1];
    const int nn = sdgoods_appdata_wifi_net_list(ns, SDGOODS_WIFI_NET_MAX);

    int n = 0;
    if (has_last) {                                  /* 第 0 位：上一次连上的 */
        snprintf(ssids[0],  SDGOODS_WIFI_NAME_MAX + 1, "%s", last);
        snprintf(passes[0], SDGOODS_WIFI_PASS_MAX + 1, "%s", lastpass);
        n = 1;
    }
    for (int i = 0; i < nn && n < max; i++) {
        if (ns[i][0] == '\0') {
            continue;
        }
        if (has_last && strcmp(ns[i], last) == 0) {
            continue;                                /* 已经在第 0 位，别重复 */
        }
        /* 显式精度 = 目标容量。与裸 "%s" **逐字符等价**（snprintf 本来就按目标容量截断），
         * 只是把"输出上界"告诉编译器：-O2 下 GCC 的 -Wformat-truncation 会拿 ns[i] 的
         * 声明长度(264) 与目标(33) 相比而报错（-Og 不做这个范围分析，所以以前不报）。
         * SSID 上限本来就是 32 字符（IEEE 802.11），超长名截断是**原本的意图**。 */
        snprintf(ssids[n], SDGOODS_WIFI_NAME_MAX + 1, "%.*s", (int)SDGOODS_WIFI_NAME_MAX, ns[i]);
        n++;
    }
    for (int i = has_last ? 1 : 0; i < n; i++) {     /* 其余的密码只能回 nets.cfg 查 */
        char p[SDGOODS_WIFI_PASS_MAX + 1];
        if (!sdgoods_appdata_wifi_net_load(ssids[i], p, sizeof(p))) {
            p[0] = '\0';                             /* 库里没这条 ⇒ 按开放网络处理 */
        }
        snprintf(passes[i], SDGOODS_WIFI_PASS_MAX + 1, "%s", p);
    }
    /* 只打名字与条数：密码明文绝不进日志（串口日志经常被贴进 issue / 聊天记录）。 */
    ESP_LOGI(TAG, "wifi creds: %d net(s) offered, first='%s'", n, n ? ssids[0] : "-");
    return n;
}
