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

/*
 * sdgoods_swipe_page.c —— 二级页统一手势仲裁层（2026-10-21）
 *
 * 判据**逐条抄自** sdgoods_cc.c 的滑块页手势层（`SL_G_*` / `sl_g_pressing` /
 * `sl_g_released`），四个常量同值：
 *     SL_G_LOCK_PX 10 · SL_G_BACK_EDGE 24 · SL_G_BACK_MIN 64 · SL_G_UP_MIN 50 · SL_G_UP_Y0 232
 * ⇒ 亮度 / 音量页与其余各页从此是**同一套手感**。改这里必须同时看 sdgoods_cc.c
 *   那两个宏块，别让两边再漂开（这正是本文件存在的理由）。
 *
 * 【为什么不能直接复用那两条老捕获层】
 *   ① 上滑带只有 x 74..285 ⇒ 底部两侧上滑无反应（滑块页全屏有反应）；
 *   ② 返回要求 `dx > 2·|dy|`，而滑块页只要求 `|dx| > |dy|` ⇒ 斜一点滑，滑块页
 *      返回、其它页忽略；
 *   ③ 老实现是**松手时一次性判**，滑块页是**先锁方向再判** ⇒ "先横后竖"的抖动
 *      在老实现里既不返回也不上滑（滑了等于没滑），在滑块页里锁定横 = 返回。
 *
 * 【为什么是一个层而不是两个】两条手势在左下角重叠（x≤24 且 y≥232）。两个捕获层
 *   谁在上谁就吃掉对方；老代码靠"上滑带从 x=74 起"回避重叠，代价就是①。
 *   合成一个层后：按下记起点 → 首次有效移动锁定模式 → 松手按锁定的模式判位移。
 *
 * 【层级】move_background（与两条老层一致）⇒ 按钮 / 列表在上，点按与滚动不受影响。
 *   只有页面空白区域的手势进本层。这是刻意的：从按钮上起手不该同时是"返回"。
 */

#include "sdgoods_swipe_page.h"

#include "esp_log.h"
#include "esp_heap_caps.h"

static const char *TAG = "swipe_page";

/* 2026-10-22 第二轮：用户口径「控制中心的关于页、设置页、设置里的数据/网络/设备/语言页，
 * 返回上一级的手势比较难触发，请优化」。
 *
 * 先量出旧口径到底窄在哪（真机 `{x,y,dx,dy,frames!` 合成手势，控制中心→设置→Data 页，
 * 起手 y=150 纯右拖 100px，读 `swipe_page: start=… -> …`）：
 *     x=6/14/24 → BACK        x=25/32/40/50/60/80 → ignore
 *   ⇒ **起手点必须落在最左 24px 里**，25 就判 ignore。360 宽的圆屏、面板边缘还有一圈
 *     摸不到的死区（`x < 6` 不上报）⇒ 真实有效带其实只有 6..24 = 19px 宽，
 *     手指落点稍有偏移就落空 —— 这正是"难触发"的主因。
 *   第二条（同样量过）：斜一点就废。总位移 100 横 / 80 竖 ⇒ BACK；横 100 / 竖 160 ⇒ ignore。
 *     拇指从屏幕左缘起手时轨迹天然是弧线（下压→右推），纵向分量经常超过一半。
 *   第三条（读代码）：方向**一次锁定终身**。首次超过 10px 的移动若判成 ignore，本次手势
 *     后面再横着划到哪儿都不再改判 —— 手一抖先往下 11px，这次手势就"死了"。
 *
 * 三处改动，逐条对应：
 *   ① `SP_BACK_EDGE` 24 → **48**。48 不是随手取的：本仓各二级页**最左的可点控件左沿
 *      都在 50 或更右** —— 设置页圆键（圆心 x=84、直径 68 ⇒ 左沿 50）、语言页文字键
 *      （宽 240 居中 ⇒ 左沿 60）、设备页 Pair/Unpair（x=117/243、宽 116 ⇒ 左沿 59）、
 *      网络页列表行（宽 260 居中 ⇒ 左沿 50）、关于页 Reset（宽 200 居中 ⇒ 左沿 80）。
 *      ⇒ 48 恰好在"最左控件左沿 − 2"上，把能扩的空地全吃掉、又不侵入任何键。
 *      （⚠️ 手势层在 `move_background`、压在控件之下 ⇒ 就算扩过头也只是"那一段收不到"，
 *        不会抢点按；但收不到的扩展等于没扩，所以按上面这组左沿卡死。）
 *   ② 角度 `adx > ady` → `adx*3 >= ady*2`（横向 ≥ 纵向的 2/3 即算"以横为主"）。
 *      页面上没有横向可滚的控件（网络页的列表只开 `LV_DIR_VER`），所以"往右推"在本层
 *      没有第二种语义；把 2/3 这一档让给弧线轨迹，不会与任何真实操作抢。
 *      ⚠️ 上滑那一条仍要求 `ady > adx`（竖为主）⇒ 两条不会同时成立；
 *        底部带内"右下斜"归上滑的反面（不返回），这是刻意的：底部带本来就给上滑。
 *   ③ 锁定不再是"一锤定音"：判成 ignore 之后，若**起手点仍在左缘带内**且累计
 *      `dx ≥ SP_REJUDGE_PX` 且满足 ② 的角度，则改判 BACK。只允许 IGNORE → BACK 单向，
 *      BACK/UP 一旦定下就不改（否则一次手势可能既返回又上滑）。
 *
 * 另外补一条**完成时机**：原来只在 RELEASED 判，`PRESS_LOST` 直接丢弃。
 *   从屏幕最左缘起手往右推，手指很容易先滑出面板可上报区，`PRESS_LOST` 一来这次手势
 *   就白做了（用户感受正是"滑了没反应"）。现在 LOST 时若已锁定并已滑够，同样执行一次，
 *   用 `s_fired` 保证一次手势只派发一次回调。
 *
 * 判据口径未变：全程仍然只认"**起手点** + **锁定模式** + **松手位移**"三件事，
 * 没有任何一条依赖"页面里有没有按钮"，因此同一套阈值对所有二级页一致生效。 */

/* 与 sdgoods_cc.c 滑块页同值（见文件头的对照表）。
 * 🔴 2026-10-22 起，除 `SP_BACK_EDGE` 外都与滑块页继续同值；EDGE 是**有意分档**的：
 *    滑块页那条横向滑条（居中、宽约 280 ⇒ 左沿 ≈40）压在左缘带里，把 EDGE 扩到 48
 *    会让"从滑条左端往右拖"变成返回。滑块页因此保持 24，普通页用 48。 */
#define SP_LOCK_PX    10   /* 首次有效移动：小于它 = 手抖 / 点按 */
#define SP_BACK_EDGE  48   /* 左缘起手上限（2026-10-22：24 → 48，理由见上） */
#define SP_BACK_MIN   48   /* 返回所需横向位移（2026-10-22：64 → 48，够短才敢起手） */
#define SP_UP_MIN     44   /* 上滑所需纵向位移（2026-10-22：50 → 44） */
#define SP_UP_Y0     232   /* 上滑起手下限（= SWIPE_UP_Y / SL_G_UP_Y0）；只给**无滚动目标**的页用 */
/* 「快速退出热区」（2026-10-24 第三轮）：有滚动目标的页里，起手 y ≥ 这个值且向上 ⇒
 * 直接判「回主页」，不进滚动。取值理由见 sp_pressing 的 ②b。 */
#define SP_UP_HOT_Y0 300
#define SP_REJUDGE_PX 24   /* ignore 改判 BACK 所需的累计横向位移 */

typedef enum {
    SP_NONE = 0,   /* 还没定方向（抖动区内） */
    SP_BACK,       /* 已锁定：左缘右滑返回 */
    SP_UP,         /* 已锁定：底部上滑 */
    SP_SCROLL,     /* 已锁定：本次手势用来滚 `scroll` 指向的容器（见 bind_scroll） */
    SP_IGNORE,     /* 已锁定：这条边/这个方向不管（本次手势不再改变） */
} sp_mode_t;

/* 回调挂在捕获层的事件 user_data 上（**不能用全局单例**）：同一时刻可能有多个
 * 页面对象并存（例如设置页与它打开的语言页），用全局会把回调指到已销毁的那一页。 */
typedef struct {
    void (*on_back)(void);
    void (*on_up)(void);
    /* 「全屏上下滑 = 滚这个容器」（可为 NULL = 本页不接管竖向拖动，行为与老版本一致）。
     * 🔴 存的是**句柄的地址**，不是句柄 —— 网络页的列表容器由 `wifi_body_rebuild()`
     *    在扫描回来后才建（绑定时还是 NULL），每轮刷新又会删了重建。存指针值的话
     *    绑完就是永久 NULL。每次用到时读 `*scroll_ref` 拿当前值。 */
    lv_obj_t **scroll_ref;
} sp_cbs_t;

/* 单触摸点 ⇒ 起点与锁定模式用全局是安全的（与两条老捕获层同一取舍）。 */
static lv_coord_t s_px;
static lv_coord_t s_py;
/* SP_SCROLL 期间的"上一个触点 y"：滚动按**增量**施加（见 sp_pressing）。 */
static lv_coord_t s_sy_last;
/* 本次手势里列表**实际**滚动了多少像素（累加绝对值，见 sp_pressing 的 SP_SCROLL 分支）。
 * 🔴 为什么**不**用 `lv_obj_get_scroll_bottom()<=0` 判「到底」（第一版就是那么写的，真机假红）：
 *    它按子对象 `coords.y2` 算，而子对象是刚 `lv_obj_create` 出来的，**布局还没跑**
 *    ⇒ coords 全 0 ⇒ 函数返回 0 ⇒ 9 个网络、列表明明在顶部也判成「已到底」
 *    ⇒ 第一次上滑就把页面关掉了。实测日志：
 *        scroll lock: start=(180,300) dy=-12 **at_end=1** scroll_y=0   ← 假绿变假红
 *    `lv_obj_scroll_by_bounded()` 内部会先 `lv_obj_update_layout()`，所以**滚动量是真的**，
 *    只有"到底没到底"这个推断是假的 ⇒ 改判据为「有没有滚动」就不会被布局时序骗。 */
static int        s_scroll_moved;

/* 本次手势里「手指还在往上走、但列表已经顶到底吃不下」的**累计超滚量**（px，只增不清零，
 * 直到手指改成向下走）。这是 2026-10-24 第三轮的核心判据 —— 用户口径：
 *   「还是很难上滑返回首页，请优化」。
 *
 * 2.3.7 的判据是「整段手势 `moved == 0` 才算退出」，听着保守、实际不可用：
 *   列表有 372px 内容，用户想退出时手指自然先滚列表 ⇒ `moved > 0` ⇒ 这次手势白做；
 *   就算他真滚到了底，**只要这一个手势里滚过 1px 就永不退出**，必须松手再来一次。
 * 现在改成看**超滚**：
 *   · 列表还能滚 ⇒ 超滚恒为 0，怎么拖都不退出（全屏滚动不受影响）；
 *   · 滚到底后继续上推 ⇒ 每帧把「想要但没吃下」的那部分累加，攒够 SP_UP_MIN 就退出。
 *   ⇒ 一次连贯的"滑到底再往上顶一下"即可回到主页，不用停顿、不用第二次手势。
 * `s_scroll_moved` 保留：它只用于日志与回归对照（"到底"后它就不再增长）。 */
static int        s_over_up;


/* 最后一个已知触点（`sp_pressing` 每帧更新）—— 只给 `PRESS_LOST` 用：那一下拿不到
 * 可靠坐标，而"丢手前最后在哪"正是它要判的位移终点。 */
static lv_coord_t s_lx;
static lv_coord_t s_ly;
static sp_mode_t  s_mode;
/* 本次手势是否已经派发过回调。`PRESS_LOST` 也会执行（见文件头"完成时机"那一段），
 * 而 LOST 之后 LVGL 有时还会补一次 RELEASED ⇒ 没有这个标志就会**返回两次**
 * （第二次落在已经删掉的页上：`s_about` 已然 NULL，通常是空操作，但语言页/网络页
 *  的 back 会重复建对象，症状是"返回后画面闪一下"）。 */
static bool       s_fired;

static const char *sp_mode_name(sp_mode_t m)
{
    switch (m) {
    case SP_BACK:   return "back";
    case SP_UP:     return "up";
    case SP_SCROLL: return "scroll";
    case SP_IGNORE: return "ignore";
    default:        return "none";
    }
}

static void sp_pressed(lv_event_t *e)
{
    (void)e;
    s_mode  = SP_NONE;
    s_fired = false;
    s_scroll_moved = 0;
    s_over_up      = 0;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    s_px = p.x;
    s_py = p.y;
    s_sy_last = p.y;
    s_lx = p.x;
    s_ly = p.y;
}

static void sp_pressing(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    s_lx = p.x;   /* 最新触点：PRESS_LOST 时用它当位移终点（见 sp_lost） */
    s_ly = p.y;
    const int dx = (int)p.x - (int)s_px;
    const int dy = (int)p.y - (int)s_py;
    const int adx = dx < 0 ? -dx : dx;
    const int ady = dy < 0 ? -dy : dy;

    /* 已锁定 BACK / UP：本次手势方向定死，不再改判（改判会让一次手势既返回又上滑）。 */
    if (s_mode == SP_BACK || s_mode == SP_UP) {
        return;
    }

    /* SP_SCROLL：把**增量**施加给列表容器（按累计位移施加会重复叠加 —— 手指每帧
     * 都上报一次，累计值里含上次已经滚过的部分）。
     * 🔴 方向：`lv_obj_scroll_by_bounded(obj, 0, dy)` 的 dy 是**内容位移**
     *    （内部 `_lv_obj_scroll_by_raw` 直接 `lv_obj_move_children_by(obj, 0, dy)`）
     *    ⇒ 手指上移（step<0）要内容也上移，就传 **step 本身**。
     *    （2026-10-24 首次实现传的是 `-step`，真机症状：日志 `mode=scroll -> SCROLL`
     *      全对、但屏上一个像素都不动 —— 因为它把内容往**下**推，而列表本来就在顶部
     *      ⇒ `scroll_by_bounded` 夹到 0，静默无效。判据只认像素，别只信日志。） */
    if (s_mode == SP_SCROLL) {
        sp_cbs_t *cbs = (sp_cbs_t *)lv_event_get_user_data(e);
        lv_obj_t *t = (cbs && cbs->scroll_ref) ? *(cbs->scroll_ref) : NULL;
        const int step = (int)p.y - (int)s_sy_last;
        if (t && step != 0) {
            /* 用**实际 scroll_y 增量**记「这次手势真的滚动了多少」（理由见 s_scroll_moved）。 */
            const lv_coord_t y0 = lv_obj_get_scroll_y(t);
            lv_obj_scroll_by_bounded(t, 0, step, LV_ANIM_OFF);
            const lv_coord_t y1 = lv_obj_get_scroll_y(t);
            const int got  = (int)y1 - (int)y0;   /* >0 = 内容上移（手指上移真正生效的部分） */
            const int want = -(int)step;          /* >0 = 手指在往上走 */
            s_scroll_moved += (got < 0 ? -got : got);

            /* 超滚累计（见 s_over_up 的注释）：`want > 0` 才可能攒，手指往下立刻清零
             * —— 否则"到底后上下来回蹭"会把来回的行程也攒成退出。 */
            if (want > 0) {
                int consumed = (got > 0) ? got : 0;
                if (consumed > want) {
                    consumed = want;   /* 夹住：别让浮点/夹取误差把累计减成负数 */
                }
                s_over_up += want - consumed;
            } else {
                s_over_up = 0;
            }
        }
        s_sy_last = p.y;
        return;
    }

    /* 2026-10-22 ③：判过 ignore 之后允许**单向改判** BACK。
     * 条件比首次锁定更严：起手必须在左缘带内、累计横向 ≥ SP_REJUDGE_PX、
     * 且仍满足"横向不显著小于纵向"。用累计位移而不是单帧位移 —— 单帧只看这一次
     * 回调的两点差，手指慢划时每帧只有几个像素，永远攒不够 24。 */
    if (s_mode == SP_IGNORE) {
        if (s_px <= SP_BACK_EDGE && dx > 0 &&
            adx >= SP_REJUDGE_PX && adx * 3 >= ady * 2) {
            s_mode = SP_BACK;
            ESP_LOGI(TAG, "re-judge: ignore -> BACK (start=(%d,%d) dx=%d dy=%d)",
                     (int)s_px, (int)s_py, dx, dy);
        }
        return;
    }

    if (adx < SP_LOCK_PX && ady < SP_LOCK_PX) {
        return;   /* 还在抖动区：什么都不定 */
    }
    sp_cbs_t *cbs = (sp_cbs_t *)lv_event_get_user_data(e);
    lv_obj_t *t = (cbs && cbs->scroll_ref) ? *(cbs->scroll_ref) : NULL;
    /* ① 左缘右滑（2026-10-22：横向 ≥ 纵向的 2/3 即算"以横为主"，不再要求严格大于） */
    if (s_px <= SP_BACK_EDGE && dx > 0 && adx * 3 >= ady * 2) {
        s_mode = SP_BACK;
    /* ② 底部上滑 = 「回主页」（起手 y≥232、竖为主）。
     *    🔴 2026-10-24 第二轮**收紧**：只在「本页没有滚动目标」时才走这条。
     *       上一版是"底部带内向上永不改成滚动"，真机体感是**冲突没解决**：
     *       列表只到 y≈231，用户想继续往下翻时手指天然落在 232 以下那片区域，
     *       于是"想滚列表"被判成"回主页"（本页直接关掉）。
     *       现在的分工：有列表 ⇒ 竖向一律先滚（③），到底之后的上滑在 sp_released
     *       里按 `s_scroll_at_end` 补判「回主页」；没有列表的页保持原样。 */
    } else if (!t && s_py >= SP_UP_Y0 && dy < 0 && ady > adx) {
        s_mode = SP_UP;
    /* ②b 底部热区上滑 = 「回主页」（2026-10-24 第三轮，有滚动目标的页）。
     *    为什么需要这条：光靠"滚到底再超滚"仍然要先把 372px 的内容翻完，用户体感
     *    「上滑」在这页等于「翻列表」，退出这件事根本没有可用的入口。
     *    为什么 300 不会重蹈 232 的坑：列表视口是 y 90..231，232 那条带**紧贴**列表下沿，
     *    想在下面一点的位置往上推列表的用户 100% 会被误判（2.3.5 就是这么翻车的）；
     *    300 在列表下沿再往下 69px，落在「提示横条 334」上方的空白区 —— 那里没有内容
     *    可推，向上的意图只剩"退出"一种。
     *    ⚠️ 只吃**向上**：热区内向下拖（想把列表滚回顶部）仍旧归 SP_SCROLL（③）。 */
    } else if (t && s_py >= SP_UP_HOT_Y0 && dy < 0 && ady > adx) {
        s_mode = SP_UP;
        ESP_LOGI(TAG, "up(hot): start=(%d,%d) dy=%d -> exit zone", (int)s_px, (int)s_py, dy);
    /* ③ 全屏竖向拖动 = 滚列表（2026-10-24 用户口径「列表中的上下滑动改为全屏上下滑动」）。
     *    只在 `scroll_ref` 非 NULL 的页生效；`ady >= adx` 与 ② 一样要求"以竖为主"，
     *    所以从左缘/中部横向拖不会误吃。
     *    🔴 这里**不判**"列表到底没到底"（布局时序会让那个判断说谎，见 s_scroll_moved 的注释）：
     *       先一律归滚动，松手时按 `s_scroll_moved` 回头补判「回主页」。 */
    } else if (t && ady >= adx) {
        s_mode = SP_SCROLL;
        s_sy_last = p.y;      /* 从**本帧**起算增量，锁定前的那点位移不补 */
        s_scroll_moved = 0;
        ESP_LOGI(TAG, "scroll lock: start=(%d,%d) dy=%d scroll_y=%d target=%p",
                 (int)s_px, (int)s_py, dy, (int)lv_obj_get_scroll_y(t), (void *)t);
    } else {
        s_mode = SP_IGNORE;   /* 例如从页面中部横拖：不从这儿离开本页（可被上面那段改判） */
    }
}

static void sp_released(lv_event_t *e)
{
    sp_cbs_t *cbs = (sp_cbs_t *)lv_event_get_user_data(e);
    const sp_mode_t m = s_mode;
    s_mode = SP_NONE;

    lv_point_t p;
    lv_indev_t *indev = lv_indev_get_act();
    if (indev) {
        lv_indev_get_point(indev, &p);
    } else {
        p.x = s_px;
        p.y = s_py;
    }
    const int dx = (int)p.x - (int)s_px;
    const int dy = (int)p.y - (int)s_py;

    const bool hit_back = (m == SP_BACK && cbs && cbs->on_back && dx >= SP_BACK_MIN);
    /* 「上滑回主页」有三条来源（2026-10-24 第三轮）：
     *   ① `SP_UP`：起手在底部热区（有列表）或本页**没有**滚动目标（老口径 y≥232）；
     *   ② `SP_SCROLL` 且 `s_over_up >= SP_UP_MIN`：列表已被顶到底、手指还在继续往上推
     *      （"滑到底再顶一下" ⇒ 一次连贯手势即可退出，不必松手重来）。
     * ⚠️ 不再要求 `moved == 0`：那个判据让"滚过 1px 就永不退出"，正是 2.3.7 难用的原因。 */
    const bool hit_up_over = (m == SP_SCROLL && s_over_up >= SP_UP_MIN && cbs && cbs->on_up);
    const bool hit_up = hit_up_over ||
                        (m == SP_UP && cbs && cbs->on_up && dy <= -SP_UP_MIN);

    const char *verdict = hit_back ? "BACK" : hit_up ? (hit_up_over ? "UP(over-scroll)" : "UP")
                          : (m == SP_SCROLL) ? "SCROLL" : "ignore";
    /* 判据日志：起手点 / 总位移 / 锁定模式 / 滚动量 / 超滚量 / 结论，一行能看清为什么触发或不触发。 */
    ESP_LOGI(TAG, "start=(%d,%d) dx=%d dy=%d mode=%s moved=%d over=%d -> %s%s",
             (int)s_px, (int)s_py, dx, dy, sp_mode_name(m), s_scroll_moved, s_over_up, verdict,
             s_fired ? " (already fired on LOST)" : "");
    /* 滚动的收尾自证：**滚动量必须能在日志里读出来**（否则"锁了但没动"看不出来 ——
     * 2026-10-24 的真机就是这样，日志全绿、屏上零位移）。 */
    if (m == SP_SCROLL) {
        lv_obj_t *t = (cbs && cbs->scroll_ref) ? *(cbs->scroll_ref) : NULL;
        ESP_LOGI(TAG, "scroll end: dy=%d scroll_y=%d left_to_bottom=%d (target=%p)", dy,
                 t ? (int)lv_obj_get_scroll_y(t) : -9999,
                 t ? (int)lv_obj_get_scroll_bottom(t) : -9999, (void *)t);
    }

    /* 🔴 必须 async：回调通常要 `lv_obj_del()` 当前页，
     *    在 RELEASED 回调里删掉事件源 = 派发途中销毁对象树。 */
    if (s_fired) {
        return;   /* PRESS_LOST 已经派发过：一次手势只算一次 */
    }
    if (hit_back) {
        s_fired = true;
        lv_async_call((lv_async_cb_t)cbs->on_back, NULL);
    } else if (hit_up) {
        s_fired = true;
        lv_async_call((lv_async_cb_t)cbs->on_up, NULL);
    }
}

/* PRESS_LOST：手指滑出可上报区（从屏幕左缘起手时很常见）/ 被别的对象抢走。
 *
 * 老实现这里只清 `s_mode` ⇒ 用户"从最左边往右推、推到一半手指出了面板"这一次
 * 手势就**什么也没发生**（这正是"难触发"的体感来源之一：明明滑了）。
 * 现在：只要已经锁定 BACK/UP 且位移已够，就在这里完成，并置 `s_fired`
 * 让随后可能补发的 RELEASED 不再重复执行。
 *
 * ⚠️ 这里**拿不到可靠的最新坐标**（LOST 时 `lv_indev_get_act()` 可能已为 NULL），
 *    所以用 `s_lx/s_ly` —— 它是 `sp_pressing` 每帧记下的最后一个点，
 *    也就是"丢手之前手指所在的位置"，正是我们要判的那个位移。 */
static void sp_lost(lv_event_t *e)
{
    sp_cbs_t *cbs = (sp_cbs_t *)lv_event_get_user_data(e);
    const sp_mode_t m = s_mode;
    s_mode = SP_NONE;
    if (s_fired || !cbs) {
        return;
    }
    const int dx = (int)s_lx - (int)s_px;
    const int dy = (int)s_ly - (int)s_py;
    /* ⚠️ `SP_SCROLL` 在这里**不补判**「回主页」（哪怕 `s_over_up` 已经够）：
     *    丢手是因为手指滑出了面板可上报区，"滚到底所以想退出"与"滑出屏幕"分不清，
     *    而回主页会把整页拆掉 —— 宁可这次不响应，也不误关（正常松手仍走 RELEASED）。
     *    热区那条（SP_UP）不受影响：它的判据是总位移，与"到底没到底"无关。 */
    const bool hit_back = (m == SP_BACK && cbs->on_back && dx >= SP_BACK_MIN);
    const bool hit_up   = (m == SP_UP   && cbs->on_up   && dy <= -SP_UP_MIN);
    if (!hit_back && !hit_up) {
        return;
    }
    s_fired = true;
    ESP_LOGI(TAG, "lost: start=(%d,%d) dx=%d dy=%d mode=%s -> %s (press-lost, fire here)",
             (int)s_px, (int)s_py, dx, dy, sp_mode_name(m), hit_back ? "BACK" : "UP");
    lv_async_call((lv_async_cb_t)(hit_back ? cbs->on_back : cbs->on_up), NULL);
}

static void sp_deleted(lv_event_t *e)
{
    sp_cbs_t *cbs = (sp_cbs_t *)lv_event_get_user_data(e);
    if (cbs) {
        heap_caps_free(cbs);
    }
}

lv_obj_t *sdgoods_swipe_page_bind(lv_obj_t *scr, void (*on_back)(void), void (*on_up)(void))
{
    return sdgoods_swipe_page_bind_scroll(scr, on_back, on_up, NULL);
}
/* 2026-10-24：`scroll_ref` = 「本页竖向拖动要滚哪个容器」的**句柄地址**（可为 NULL）。
 * 传地址而不是指针值，是因为调用方的容器常常在绑定之后才建、且会删了重建
 * （网络页的列表由 wifi_body_rebuild() 每轮重建）。 */
lv_obj_t *sdgoods_swipe_page_bind_scroll(lv_obj_t *scr, void (*on_back)(void),
                                        void (*on_up)(void), lv_obj_t **scroll_ref)
{
    if (!scr || (!on_back && !on_up)) {
        return NULL;
    }
    sp_cbs_t *cbs = (sp_cbs_t *)heap_caps_malloc(sizeof(sp_cbs_t), MALLOC_CAP_8BIT);
    if (!cbs) {
        ESP_LOGW(TAG, "bind: no mem for ctx (back=%p up=%p)", (void *)on_back, (void *)on_up);
        return NULL;
    }
    cbs->on_back = on_back;
    cbs->on_up   = on_up;
    cbs->scroll_ref = scroll_ref;

    lv_obj_t *cat = lv_obj_create(scr);
    lv_obj_remove_style_all(cat);
    /* 全屏：上滑要在**底部任意 x** 都能起手（滑块页就是全屏），返回靠起手 x≤24 限边。
     * 注意这两个条件在左下角重叠 —— 正因为如此才必须由**一个**层来仲裁（见文件头）。 */
    lv_obj_set_size(cat, 360, 360);
    lv_obj_set_pos(cat, 0, 0);
    lv_obj_clear_flag(cat, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cat, LV_OBJ_FLAG_CLICKABLE);
    /* PRESS_LOCK：滑动中手指会离开本层，锁死按下所有权，否则 PRESS_LOST ⇒ RELEASED 丢失。 */
    lv_obj_add_flag(cat, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_move_background(cat);   /* 压在按钮 / 列表之下：点按与滚动不受影响 */

    lv_obj_add_event_cb(cat, sp_pressed,  LV_EVENT_PRESSED,    (void *)cbs);
    lv_obj_add_event_cb(cat, sp_pressing, LV_EVENT_PRESSING,   (void *)cbs);
    lv_obj_add_event_cb(cat, sp_released, LV_EVENT_RELEASED,   (void *)cbs);
    /* LOST 也要 cbs：丢手时若已滑够就**在这里完成**（理由见 sp_lost 上面那段）。 */
    lv_obj_add_event_cb(cat, sp_lost,     LV_EVENT_PRESS_LOST, (void *)cbs);
    lv_obj_add_event_cb(cat, sp_deleted,  LV_EVENT_DELETE,     (void *)cbs);

    ESP_LOGI(TAG, "bind: layer 360x360 (back=%s up=%s, edge<=%d back>=%d up_y>=%d up<=-%d, scroll=%s%s)",
             on_back ? "yes" : "no", on_up ? "yes" : "no",
             SP_BACK_EDGE, SP_BACK_MIN, SP_UP_Y0, SP_UP_MIN,
             scroll_ref ? "yes" : "no",
             scroll_ref ? " (vertical scrolls; up = hot zone y>=300 or over-scroll>=44)" : "");
    return cat;
}
