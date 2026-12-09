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
"""检查「保留引脚」有没有被业务代码直接占用。

为什么要这道守卫：strap 引脚（0 / 3 / 45 / 46）、USB 数据脚（19 / 20）、UART0
下载口（43 / 44）的问题**既不在编译期也不在运行期暴露**，只在刷机 / 复位那一瞬间
发作 —— 编译通过、设备也能正常跑，客户却再也刷不回去。唯一的拦截点就是静态检查。

保留清单的唯一出处是 `components/sdgoods_board/include/board_pins.h` 顶部注释里的
`BOARD_RESERVED_PINS:` 那一行。本脚本会：

    ① 校验那一行还在、且与脚本内置的集合一致（防「清单被删就没人拦」）；
    ② 扫描源码，报出直接用字面量占用保留引脚的写法。

用法：

    python3 tools/check_reserved_pins.py                  # 扫本仓库
    python3 tools/check_reserved_pins.py --root <目录>     # 扫派生工程 / AI 生成的代码
    python3 tools/check_reserved_pins.py --json           # 给 AI / CI 解析
    python3 tools/check_reserved_pins.py --selftest       # 自检：正反两向都得真报

退出码：
    0  通过（且确实扫到了文件）
    1  有违规
    2  用法错误，或一个可扫文件都没扫到（「零文件」不算通过 —— 那说明筛选逻辑坏了）
"""

import argparse
import json
import os
import re
import sys

# ── 唯一硬编码：与 board_pins.h 的 BOARD_RESERVED_PINS 行必须一致 ────────────────
RESERVED = (0, 3, 19, 20, 43, 44, 45, 46)

MARKER = "BOARD_RESERVED_PINS:"
MARKER_FILE = "components/sdgoods_board/include/board_pins.h"

SCAN_EXT = (".c", ".h", ".cpp", ".hpp")
SKIP_DIRS = {"build", "managed_components", "patches", "__pycache__", ".git", "node_modules"}
SKIP_SUFFIX = (".bak",)

# 引用了保留引脚的写法。每条都能给出「为什么危险」的人话理由。
R_GPIO_NUM = re.compile(r"\bGPIO_NUM_(\d+)\b")
R_SHIFT = re.compile(r"\b1U?LL\s*<<\s*(\d+)\b")
R_GPIOCALL = re.compile(
    r"\bgpio_(?:set_level|get_level|reset_pin|set_direction|hold_en|hold_dis|input_enable_output|output_enable|input_disable)\s*\(\s*(\d+)\b")
R_CAST = re.compile(r"\(\s*gpio_num_t\s*\)\s*(\d+)\b")
R_GPIOVAR = re.compile(r"\bgpio_num_t\s+\w+\s*=\s*(\d+)\b")
R_PINDEF = re.compile(r"^\s*#\s*define\s+(\w+)\s+(\d+)\b")

REASONS = {
    45: "45 = VDD_SPI 电压选择；复位时被拉高会把 flash 供电切到 1.8V，直接硬砖",
    19: "19 = USB D−；一配就断线，且复位回不来",
    20: "20 = USB D+；一配就断线，且复位回不来",
    0: "0 = 启动模式 strap；复位时被拉低会每次上电进下载模式，固件永不运行",
    43: "43 = UART0 TXD = ROM 下载口；占用会堵死 USB 失效后的保底救砖通道",
    44: "44 = UART0 RXD = ROM 下载口；占用会堵死 USB 失效后的保底救砖通道",
    3: "3 = JTAG 源 strap + 功放使能，平台层已占用",
    46: "46 = ROM 日志开关 strap",
}


def _reason(pin):
    return REASONS.get(pin, "保留引脚")


def neutralize(text):
    """把注释**和字符串 / 字符字面量的内容**替换成空格（保留换行与引号位置）。

    为什么连字符串也要清：
      · 不删 `//` 会把串里出现的 `//` 当注释起点，吞掉后半行 ⇒ 假绿；
      · 但串里的 `GPIO_NUM_19` 又不是真的占用引脚（日志 / 文档字符串里常提到它）
        ⇒ 若不清串内容就是假红，假红多了没人会留着这道守卫。
    引脚不可能"从字符串里被用"，所以清掉串内容只减假红、不减能力。
    """
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
        elif c == "/" and nxt == "*":
            out.append(" ")
            out.append(" ")
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append(" ")
                out.append(" ")
                i += 2
        elif c in "\"'":
            quote = c
            out.append(quote)
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    out.append(" ")
                    out.append(" ")
                    i += 2
                    continue
                if text[i] == quote:
                    out.append(quote)
                    i += 1
                    break
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def scan_text(rel_path, text):
    """返回违规列表 [(行号, 原文行, 理由)]。纯函数，--selftest 直接喂合成样本。"""
    findings = []
    orig_lines = text.split("\n")
    for lineno, line in enumerate(neutralize(text).split("\n"), start=1):
        for regex, why in ((R_GPIO_NUM, "GPIO_NUM_n 字面量"),
                           (R_SHIFT, "pin_bit_mask 里的数字"),
                           (R_GPIOCALL, "gpio_* 调用传了数字"),
                           (R_CAST, "强转成 gpio_num_t 的数字"),
                           (R_GPIOVAR, "gpio_num_t 变量赋了数字")):
            for m in regex.finditer(line):
                pin = int(m.group(1))
                if pin in RESERVED:
                    raw = orig_lines[lineno - 1].strip() if lineno - 1 < len(orig_lines) else ""
                    findings.append((lineno, raw, "%s —— %s" % (why, _reason(pin))))
        m = R_PINDEF.match(line)
        if m and ("GPIO" in m.group(1).upper() or "PIN" in m.group(1).upper()):
            pin = int(m.group(2))
            if pin in RESERVED:
                raw = orig_lines[lineno - 1].strip()
                findings.append((lineno, raw, "#define 新引脚常量用了保留脚 —— %s" % _reason(pin)))
    return findings


def iter_sources(root):
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(d for d in dirnames
                             if d not in SKIP_DIRS and not d.startswith("build_"))
        for name in sorted(filenames):
            if not name.endswith(SCAN_EXT) or name.endswith(SKIP_SUFFIX):
                continue
            full = os.path.join(dirpath, name)
            yield os.path.relpath(full, root)


def check_marker(root):
    """校验保留清单那一行还在、且集合与脚本一致。返回 (ok, 说明)。"""
    path = os.path.join(root, MARKER_FILE)
    if not os.path.isfile(path):
        return False, "找不到 %s（保留清单的出处文件不在了）" % MARKER_FILE
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            at = line.find(MARKER)
            if at >= 0:
                got = tuple(sorted(int(x) for x in re.findall(r"\d+", line[at + len(MARKER):])))
                if got == RESERVED:
                    return True, "清单在位：%s" % " ".join(str(p) for p in got)
                return False, "清单与脚本不一致：文件 %s / 脚本 %s" % (got, RESERVED)
    return False, "%s 里找不到 `%s` 那一行（清单被删了？）" % (MARKER_FILE, MARKER)


def run_scan(root):
    files, all_findings = 0, []
    for rel in iter_sources(root):
        if rel.replace(os.sep, "/") == MARKER_FILE:
            continue  # 授权文件：只校验清单，不查用法（平台层合法用 3 / 45 / 46）
        try:
            with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as f:
                text = f.read()
        except OSError as e:
            print("⚠️  读不出 %s：%s（未计入扫描数）" % (rel, e), file=sys.stderr)
            continue
        files += 1
        for lineno, raw, why in scan_text(rel, text):
            all_findings.append({"file": rel.replace(os.sep, "/"), "line": lineno,
                                 "text": raw, "why": why})
    return files, all_findings


def selftest():
    """正反两向都得真报：只测「会报红」等于不知道它会不会恒红。"""
    cases = [
        ("pos", "#define MY_LED_GPIO GPIO_NUM_45", 1),
        ("pos", "  .pin_bit_mask = 1ULL << 19,", 1),
        ("pos", "gpio_set_level(0, 1);", 1),
        ("pos", "gpio_num_t p = (gpio_num_t)44;", 1),
        ("pos", "#define MY_BTN_PIN 20", 1),
        ("neg", "/* GPIO_NUM_45 是保留脚，别用 */", 0),
        ("neg", "int timeout_ms = 43000;  /* 44 和 43 只是普通数字 */", 0),
        ("neg", "#define BOARD_LCD_GPIO_RST 9", 0),
        ("neg", "  .pin_bit_mask = 1ULL << BOARD_BAT_CONTROL_GPIO,", 0),
        ("neg", 'const char *u = "http://x/GPIO_NUM_19";  // 串里不算', 0),
        ("pos", 'const char *u = "http://x"; gpio_set_level(45, 1);', 1),
    ]
    bad = []
    for kind, text, want in cases:
        got = len(scan_text("<selftest>", text))
        if got != want:
            bad.append("%s 样例期望 %d 条、实得 %d 条：%s" % (kind, want, got, text))
    if bad:
        print("❌ 自检失败（守卫本身有问题，先修它再看业务代码）：")
        for b in bad:
            print("   " + b)
        return 1
    print("✅ 自检通过：%d 个正样例全部报红，%d 个反样例全部不报（含注释 / 字符串 / 宏 / 大数字）"
          % (sum(1 for c in cases if c[0] == "pos"), sum(1 for c in cases if c[0] == "neg")))
    return 0


def main():
    ap = argparse.ArgumentParser(description="检查保留引脚是否被业务代码直接占用")
    ap.add_argument("--root", default=None, help="扫描根目录（默认本仓库根）")
    ap.add_argument("--json", action="store_true", help="输出结构化 JSON（给 AI / CI）")
    ap.add_argument("--selftest", action="store_true", help="只跑守卫自检（正反两向）")
    args = ap.parse_args()

    if args.selftest:
        return selftest()

    root = args.root or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if not os.path.isdir(root):
        print("✗ --root 不是目录：%s" % root, file=sys.stderr)
        return 2

    marker_ok, marker_msg = check_marker(root)
    files, findings = run_scan(root)

    if args.json:
        print(json.dumps({"ok": marker_ok and not findings and files > 0,
                          "root": root, "files_scanned": files,
                          "marker": {"ok": marker_ok, "detail": marker_msg},
                          "reserved": list(RESERVED),
                          "violations": findings}, ensure_ascii=False, indent=2))
    else:
        print("根目录：%s" % root)
        print("清单：%s %s" % ("✅" if marker_ok else "❌", marker_msg))
        if findings:
            print("❌ 违规 %d 条：" % len(findings))
            for f in findings:
                print("   %s:%d  %s" % (f["file"], f["line"], f["text"]))
                print("      └ %s" % f["why"])
        elif files == 0:
            print("❌ 一个可扫文件都没找到 —— 结论不可信（这是筛选逻辑坏了，不是「干净」）")
        else:
            print("✅ 通过：%d 个源文件里没有直接占用保留引脚的写法" % files)
        print("SDG_SUMMARY: files=%d violations=%d marker=%s"
              % (files, len(findings), "ok" if marker_ok else "bad"))

    # 顺序有意义：先把「一个文件都没扫到」判掉 —— 那时既没有命中也没有清单，
    # 给 1（有违规）会误导成"查出了问题"，给 0 会误导成"干净"。只能 2。
    if files == 0:
        return 2
    if not marker_ok or findings:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
