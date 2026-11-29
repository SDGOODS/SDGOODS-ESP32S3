#!/usr/bin/env python3
# 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程 · 开发工具
# https://github.com/SDGOODS/SDGOODS-ESP32S3
#
# Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
# 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
#   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
# SPDX-License-Identifier: Apache-2.0
#
# 本工具以 Apache-2.0 发布：可自由商用。详见 LICENSING.md。
#

"""把「谷仓牧场完整控制中心」profile 应用到派生工程（全勾选时调用）。

来源：profiles/full-control-center/ —— 从谷仓牧场（SUPERFARM）移植来的
8 项完整控制中心及其依赖，已验证在种子 5.5 / ESP32-S3 上干净构建通过。

用法：
    python3 tools/apply_full_cc.py <派生工程目录> [--dry-run]

只覆盖 profile 里的文件 + 改 4 处 CMake/config；不碰 app 自己的文件
（main/apps/ui_*.c、app_meta.json 等），也不做任何编译/烧录。
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SEED = HERE.parent
PROFILE = SEED / "profiles" / "full-control-center"


def _insert_unique(text: str, anchor: str, addition: str) -> str:
    """在 anchor 所在行后插入 addition（已存在则跳过）。"""
    if addition.strip() in text:
        return text
    lines = text.splitlines(keepends=True)
    for i, line in enumerate(lines):
        if anchor in line:
            lines.insert(i + 1, addition if addition.endswith("\n") else addition + "\n")
            return "".join(lines)
    raise RuntimeError("找不到锚点: " + anchor)


def apply(dst: Path, dry: bool, log: list[str]) -> None:
    if not PROFILE.is_dir():
        raise RuntimeError("找不到完整控制中心 profile: " + str(PROFILE))
    # dry-run 时目标工程还没复制出来，目录可能不存在 —— 只在真正写入时校验。
    if not dry and not (dst / "CMakeLists.txt").is_file():
        raise RuntimeError("目标不是 ESP-IDF 工程: " + str(dst))

    # 1) 覆盖/新增 profile 文件（只写相对路径，绝不越界）
    for src in sorted(PROFILE.rglob("*")):
        if not src.is_file():
            continue
        rel = src.relative_to(PROFILE)
        target = (dst / rel).resolve()
        if dst.resolve() not in target.parents:
            raise RuntimeError("越界路径: " + str(rel))
        if "cc_features.h" in rel.parts:
            continue                      # 这个由派生脚本按勾选生成，别覆盖
        log.append("%s %s" % ("~" if dry else "+", rel))
        if not dry:
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, target)

    if dry:
        log.append("~ CMakeLists/config 四处补丁（dry-run 不写）")
        return

    # 2) board CMakeLists：加 4 个源
    p = dst / "components/sdgoods_board/CMakeLists.txt"
    s = p.read_text(encoding="utf-8")
    for src_file in ("src/sdgoods_swipe_page.c", "src/sdgoods_cc_compat.c",
                     "fonts/si_yuan_black_fn_12.c", "fonts/si_yuan_black_fn_20.c"):
        if '"%s"' % src_file not in s:
            s = _insert_unique(s, 'set(SRCS', '        "%s"' % src_file)
    p.write_text(s, encoding="utf-8")

    # 3) launcher CMakeLists：加 fontpack + slot_space_adapter
    p = dst / "components/sdgoods_launcher/CMakeLists.txt"
    s = p.read_text(encoding="utf-8")
    for src_file in ("src/sdgoods_fontpack.c", "src/slot_space_adapter.c"):
        if src_file not in s:
            s = _insert_unique(s, '"src/sdgoods_cc.c"', '        "%s"' % src_file)
    p.write_text(s, encoding="utf-8")

    # 4) main CMakeLists：加 devlink 源 + json/esp_http_client 依赖
    p = dst / "main/CMakeLists.txt"
    s = p.read_text(encoding="utf-8")
    if "sdgoods_devlink.c" not in s:
        s = _insert_unique(s, 'SRCS', '        "sdgoods_devlink.c"')
    # 语言包下载器（2026-11-29）：CC 语言页走弱符号 sdgoods_fontpack_fetch，
    # 没这个 .c 就恒显示「不支持下载」。profile 覆盖文件会带进来，这里只加编译接线。
    if "sdgoods_fontpack_fetch.c" not in s:
        s = _insert_unique(s, '"sdgoods_devlink.c"', '        "sdgoods_fontpack_fetch.c"')
    # REQUIRES 必须锚定「行首的 REQUIRES 段」——文件头注释里也提到 REQUIRES，
    # 拿子串匹配会把依赖插到注释里，cmake 直接 Parse error。
    for dep in ("json", "esp_http_client"):
        if not re.search(r"^\s*\b" + dep + r"\b", s, re.M):
            m = re.search(r"^(\s*)REQUIRES\s*$", s, re.M)
            if not m:
                raise RuntimeError("main/CMakeLists.txt 找不到 REQUIRES 段")
            insert_at = m.end()
            s = s[:insert_at] + "\n" + m.group(1) + "    " + dep + s[insert_at:]
    p.write_text(s, encoding="utf-8")

    # 4b) apps_registry.c：电源键短按 → 「回主页 + 二次确认」（2026-11-29 用户口径）。
    #     全勾选控制中心才有 sdgoods_cc_power_confirm()，所以补丁放这里（不是通用模板）。
    #     语义：控制中心开着 → 先关浮层（本次消费）；已在主页 → 弹确认框（与点 Power 同一出口）。
    p = dst / "main/apps/apps_registry.c"
    if p.is_file():
        s = p.read_text(encoding="utf-8")
        if "sdgoods_cc_power_confirm" not in s:
            # include（头文件在全勾选工程一定存在，由 profile 覆盖）
            if '#include "sdgoods_cc.h"' not in s:
                s = _insert_unique(s, '#include "sdgoods_board.h"',
                                   '#include "sdgoods_cc.h"   /* sdgoods_cc_power_short / sdgoods_cc_power_confirm：电源确认 */')
            # 钩子函数 + 注册：插在 apps_register 定义之前，注册放在 set_poll 之后
            helper = (
                '/* 电源键短按（2026-11-29 用户口径，与点 Power 键同一条出口）：\n'
                ' *   · 控制中心开着 → 先关浮层（本次短按到此为止）；\n'
                ' *   · 已在主页 → 弹「是否关机 / 是否跳启动器」确认框。\n'
                ' * 返回 true = 已消费，平台层不再执行默认深睡 / 回启动器。 */\n'
                'static bool app_power_short(void)\n'
                '{\n'
                '    if (sdgoods_cc_power_short()) {\n'
                '        return true;\n'
                '    }\n'
                '    sdgoods_cc_power_confirm();\n'
                '    return true;\n'
                '}\n\n'
            )
            marker = 'void apps_register(void)'
            if marker in s:
                s = s.replace(marker, helper + marker, 1)
            reg = '    sdgoods_apps_set_poll(apps_poll);'
            if reg in s and 'sdgoods_set_power_short_handler(app_power_short)' not in s:
                s = s.replace(reg, reg + '\n    sdgoods_set_power_short_handler(app_power_short);', 1)
            p.write_text(s, encoding="utf-8")
            log.append("+ apps_registry.c：电源键短按 → 回主页二次确认")
        else:
            log.append("~ apps_registry.c：电源短按钩子已在，跳过")

    # 5) sdkconfig.defaults：LVGL 文件系统（字体包需要）
    # sdkconfig 与 sdkconfig.defaults **两处都要改**：IDF 只在 sdkconfig 里
    # 没有该符号时才去 defaults 取值；已有旧值时只改 defaults 不生效。
    for name in ("sdkconfig.defaults", "sdkconfig"):
        p = dst / name
        s = p.read_text(encoding="utf-8") if p.is_file() else ""
        for key, value in (("CONFIG_LV_USE_FS_STDIO", "y"),
                           ("CONFIG_LV_FS_STDIO_LETTER", "65"),
                           ("CONFIG_LV_FS_STDIO_PATH", '""')):
            line = "%s=%s" % (key, value)
            if re.search(r"^%s=" % re.escape(key), s, re.M):
                s = re.sub(r"^%s=.*$" % re.escape(key), line, s, flags=re.M)
            elif re.search(r"^# %s is not set" % re.escape(key), s, re.M):
                s = re.sub(r"^# %s is not set$" % re.escape(key), line, s, flags=re.M)
            else:
                s += line + "\n"
        p.write_text(s, encoding="utf-8")
    log.append("+ CMakeLists/config 补丁（sdkconfig 两处同改）")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("dst", help="派生工程目录")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    log: list[str] = []
    try:
        apply(Path(args.dst).resolve(), args.dry_run, log)
    except Exception as exc:
        print("✗ 完整控制中心应用失败: %s" % exc, file=sys.stderr)
        return 2
    for line in log:
        print(line)
    print("[apply_full_cc] %s完成，共 %d 项" %
          ("dry-run " if args.dry_run else "", len(log)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
