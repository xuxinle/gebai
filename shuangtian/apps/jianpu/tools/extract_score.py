#!/usr/bin/env python3
"""从快谱（kuaiyuepu.com）渲染出的 SVG 谱面提取结构化简谱 → score JSON。

为什么从 SVG 而不是 ctx.json 的 `notation` 文本：
  · SVG 是**渲染器真正画出来的那份**（几何即真相）：音符位置、减时线、附点、
    高低八度点、小节线、连音线全都在里面；
  · `notation`（MPN）是作者的书写源，需要自己实现一套小语言解析器才能读懂。

本版相比最初版本的修正（对齐跳谱页面）：
  1. 多页 SVG（原站把长谱分页渲染成多个 `<svg>`）——逐页纵向平移后合并提取；
  2. 歌词字号/字重按实际取（不写死 20.0；原站 22px），间奏注释（20px）/页脚（18px）/
     结尾括号编号（12px）自动排除；
  3. 歌词**跨行延续**：排在某行行首、位于该行首音左侧的歌词片段（如上一行末音拖到
     下一行行首的 “ser”）归到上一行最后一个音，而不是硬挂到本行首音；
  4. 连音弧按 `slur_left`/`slur_right` 成对配对（支持跨行：左弧在行末、右弧在下一行
     行首），取代从歌词推导的启发式；
  5. 反复记号（`|:` / `:|` / `||`）按小节线位置落回小节索引：
     repeat_from / repeat_to / first_ending_from / first_ending_end / ending_number；
  6. 结尾括号（1. / 2. 的横线与编号）解析为 ending_number 区间。

用法：
  python tools/extract_score.py <page.html> <out.json> [--meta meta.json]
    page.html : 快谱详情页 HTML（含 Kit.context.setContext(...) 的压缩上下文），
                或已渲染出的 SVG HTML。
    meta.json : 可选，覆盖 title/subtitle/composer/arranger/source/tag/bpm 等元信息。
"""
import json
import re
import sys
from collections import Counter

# 版面上这些偏移量是"符号相对音符基线"的固定位置（从 SVG 实测）：
UNDERLINE_DY = 14.9
NOTE_ROW_TOL = 0.6
LYRIC_ROW_MIN_GAP = 0.0  # 以分组的实际 y 聚类为准，不用常量

# ── 快谱 lz-string 上下文（页面内嵌的压缩 JSON） ──
_LZ_KEY = ("FINDEAXRSZHCTWKYQVUPOGJMLB" "0215937684"
           "cnpkvmobxdgjelyzsahtruiqfw" "+-$")


def lz_decompress(length, reset, getnextval):
    """lz-string 的 `_decompress`（同 Kit.lzobject.str2obj 的算法）。"""
    dictionary = []
    enlarge_in, num_bits = 4, 3
    entry = ""
    result = []
    data = {"val": getnextval(0), "position": reset, "index": 1}

    def readbits(n):
        bits, maxpower, power = 0, 1 << n, 1
        while power != maxpower:
            resb = data["val"] & data["position"]
            data["position"] >>= 1
            if data["position"] == 0:
                data["position"] = reset
                data["val"] = getnextval(data["index"])
                data["index"] += 1
            if resb > 0:
                bits |= power
            power <<= 1
        return bits

    for i in range(3):
        dictionary.append(i)
    nxt = readbits(2)
    if nxt == 0:
        c = chr(readbits(8))
    elif nxt == 1:
        c = chr(readbits(16))
    elif nxt == 2:
        return ""
    dictionary.append(c)
    w = c
    result.append(c)
    while True:
        if data["index"] > length:
            return ""
        cc = readbits(num_bits)
        if cc == 0:
            dictionary.append(chr(readbits(8)))
            cc = len(dictionary) - 1
            enlarge_in -= 1
        elif cc == 1:
            dictionary.append(chr(readbits(16)))
            cc = len(dictionary) - 1
            enlarge_in -= 1
        elif cc == 2:
            return "".join(result)
        if enlarge_in == 0:
            enlarge_in = 1 << num_bits
            num_bits += 1
        if cc < len(dictionary) and dictionary[cc] is not None:
            entry = dictionary[cc]
        elif cc == len(dictionary):
            entry = w + w[0]
        else:
            return None
        result.append(entry)
        dictionary.append(w + entry[0])
        enlarge_in -= 1
        w = entry
        if enlarge_in == 0:
            enlarge_in = 1 << num_bits
            num_bits += 1


def decode_context(html):
    """从快谱详情页解出 ctx JSON（song_name / lyric / notation / ...）。"""
    m = re.search(r'Kit\.context\.setContext\("([^"]+)"\)', html)
    if not m:
        return None
    enc = m.group(1)
    text = lz_decompress(len(enc), 32, lambda i: _LZ_KEY.find(enc[i]))
    if not text:
        return None
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        return None


# ── SVG 解析 ──

def _attrs(text):
    def get(name):
        m = re.search(r'\b' + name + r'="([^"]*)"', text)
        return m.group(1) if m else None
    return get


def _num(s, default=0.0):
    if s is None:
        return default
    s = s.strip().replace("px", "")
    try:
        return float(s)
    except ValueError:
        return default


def parse_svg_pages(html):
    """把一个或多个 `<svg>` 页合并成一份元素表（y 逐页累加，保证不重叠）。

    返回 (uses, lines, texts, page_heights)。
    """
    svgs = []
    pos = 0
    while True:
        a = html.find("<svg", pos)
        if a < 0:
            break
        b = html.find("</svg>", a)
        if b < 0:
            break
        svgs.append(html[a:b + 6])
        pos = b + 6
    if not svgs:
        return [], [], [], [], []

    uses, lines, texts, page_heights, arc_paths = [], [], [], [], []
    y_offset = 0.0
    for page in svgs:
        head = _attrs(page[:page.find(">") + 1])
        page_h = _num(head("height"), 0.0)
        # body = 去掉 <defs>...</defs> 与页脚符号定义（如有）
        ds = page.find("</defs>")
        body = page[ds + 7:] if ds >= 0 else page
        end = body.rfind("</svg>")
        if end >= 0:
            body = body[:end]

        for m in re.finditer(r"<use\b([^>]*)>", body):
            g = _attrs(m.group(1))
            href = (g("xlink:href") or g("href") or "").lstrip("#")
            uses.append({
                "href": href,
                "x": _num(g("x")),
                "y": _num(g("y")) + y_offset,
                "id": g("id") or "",
            })
        for m in re.finditer(r"<line\b([^>]*)>", body):
            g = _attrs(m.group(1))
            try:
                x1, x2 = float(g("x1")), float(g("x2"))
                y1, y2 = float(g("y1")), float(g("y2"))
            except (TypeError, ValueError):
                continue
            lines.append({
                "x1": x1, "x2": x2,
                "y1": y1 + y_offset, "y2": y2 + y_offset,
                "w": _num(g("stroke-width"), 1.0),
                "dash": g("stroke-dasharray"),
                "cap": g("stroke-linecap") or "",
            })
        for m in re.finditer(r"<text\b([^>]*)>(.*?)</text>", body, re.S):
            g = _attrs(m.group(1))
            content = re.sub(r"<[^>]+>", "", m.group(2)).strip()
            if content:
                texts.append({
                    "x": _num(g("x")),
                    "y": _num(g("y")) + y_offset,
                    "text": content,
                    "size": _num(g("font-size"), 0.0),
                })
        # 连音弧的另一种画法：`<path stroke-linecap="round" ... d="M x0 y0 C ... x1 y1 M ...">`
        # （渲染器在弧的两端不在同一行、或某些乐谱版式下会把弧铺成贝塞尔曲线而不是
        # slur_left/slur_right 两个 <use>）。两端点 = 每段“M x y ... 终点 x y”的首尾。
        for m in re.finditer(r"<path\b([^>]*)>", body):
            g = _attrs(m.group(1))
            if (g("stroke-linecap") or "") != "round":
                continue
            d = g("d") or ""
            segs = re.findall(r"M\s*([-\d.]+)\s+([-\d.]+)(.*?)(?=M\s|$)", d, re.S)
            for sx, sy, rest in segs:
                vals = re.findall(r"[-+]?\d*\.?\d+", rest)
                if len(vals) < 2:
                    continue
                ex, ey = float(vals[-2]), float(vals[-1])
                arc_paths.append({
                    "x1": float(sx), "y1": float(sy) + y_offset,
                    "x2": ex, "y2": ey + y_offset,
                })
        page_heights.append(page_h)
        y_offset += page_h
    return uses, lines, texts, page_heights, arc_paths


def digit_of(href):
    """`note_serif_3` → 3；`note_yan`(延音线 -) → None。"""
    m = re.search(r"note_serif_(\d)", href)
    return int(m.group(1)) if m else None


def _bar_kind(href):
    if href == "single_bar":
        return "single"
    if href == "repeat_end_bar":
        return "repeat_end"
    if href == "repeat_begin_bar":
        return "repeat_begin"
    if href == "double_bar":
        return "double"
    if href == "repeat_both_bar":
        return "repeat_both"
    if "bar" in href:
        return href
    return None


def derive_slurs_from_lyrics(notes):
    """兜底：无 SVG 连音弧时的歌词结构推导（保留最初判据）。"""
    slurs = []
    for i in range(len(notes) - 1):
        cur, nxt = notes[i], notes[i + 1]
        has_cur = any((ly or "").strip() for ly in (cur.get("lyrics") or []))
        has_nxt = any((ly or "").strip() for ly in (nxt.get("lyrics") or []))
        if not has_cur or has_nxt:
            continue
        if nxt.get("d") in (0, -1):
            continue
        if cur.get("d") == nxt.get("d") and cur.get("octave") == nxt.get("octave"):
            continue
        slurs.append({"from": i, "to": i + 1})
    return slurs


def extract(html, meta_override=None, ctx=None):
    uses, lines, texts, page_heights, arc_paths = parse_svg_pages(html)

    # ── 元信息（先解出来：拍号要在后续小节自证里用） ──
    if ctx is None:
        ctx = decode_context(html) or {}
    rhythm = (meta_override or {}).get("rhythm") or ctx.get("rhythm") or "4/4"
    ts_match = re.match(r"\s*(\d+)\s*/\s*(\d+)", rhythm)
    time_signature = [int(ts_match.group(1)), int(ts_match.group(2))] if ts_match else [4, 4]
    if meta_override and "timeSignature" in meta_override:
        time_signature = meta_override["timeSignature"]
    expected_beats = time_signature[0]

    # ── 谱行（系统）：按音符的 y 基线聚类 ──
    rows = sorted({round(u["y"], 2) for u in uses
                   if u["href"].startswith(("note_serif", "note_yan"))})
    merged = []
    for r in rows:
        if not merged or r - merged[-1] > 2.0:
            merged.append(r)
    rows = merged

    if not rows:
        raise SystemExit("没有找到任何音符（SVG 里没有 note_serif / note_yan）")

    # 字号：歌词字号 = 出现最多的 text 字号（原站 22）；排除间奏注释/页脚/编号
    size_hist = Counter(t["size"] for t in texts if t["size"] > 0)
    lyric_size = size_hist.most_common(1)[0][0] if size_hist else 20.0
    ending_size = min(size_hist) if size_hist else 12.0

    song_texts = [t for t in texts if abs(t["size"] - lyric_size) < 0.6]
    ending_texts = [t for t in texts if abs(t["size"] - ending_size) < 0.6]

    def underline_levels(row_y):
        """本行的减时线层：行内所有横在音符下方的粗横线，按 y 聚成若干“层”。

        不写死 dy=14.9：不同版式/曲宽下第一层横线的偏移会变（实测 13.5 / 14.9），
        两层间距固定 5（13.5/18.5/23.5 或 14.9/19.9/24.9）。
        判据：线宽≈2、水平、位于音符基线之下 6~48px、足够长。
        """
        levels = []
        for ln in lines:
            if abs(ln["w"] - 2.0) > 0.01 or abs(ln["y1"] - ln["y2"]) > 0.02:
                continue
            dy = ln["y1"] - row_y
            if not (6.0 < dy < 48.0):
                continue
            if (ln["x2"] - ln["x1"]) <= 6.0:
                continue
            levels.append((dy, ln["x1"], ln["x2"]))
        levels.sort()
        merged = []
        for dy, x1, x2 in levels:
            if merged and abs(dy - merged[-1][0]) <= 0.6:
                merged[-1][1].append((x1, x2))
            else:
                merged.append([dy, [(x1, x2)]])
        return merged  # [(dy, [(x1,x2)...])]

    def underline_count(note, level_groups):
        n = 0
        for _dy, segs in level_groups:
            for x1, x2 in segs:
                if x1 <= note["x"] + 5.6 and x2 >= note["x"] - 5.6:
                    n += 1
                    break
        return n

    def has_symbol(href, note, tol_y=10.0, tol_x=3.0):
        return any(u["href"] == href and abs(u["y"] - note["y"]) < tol_y
                   and abs(u["x"] - note["x"]) < tol_x for u in uses)

    # ── 逐行：音符 + 小节切分 + 歌词 ──
    systems = []
    for row_index, row_y in enumerate(rows):
        row_notes = sorted(
            [u for u in uses
             if abs(u["y"] - row_y) < NOTE_ROW_TOL
             and u["href"].startswith(("note_serif", "note_yan"))],
            key=lambda u: u["x"])
        bars = sorted(
            [u | {"kind": _bar_kind(u["href"])} for u in uses
             if abs(u["y"] - row_y) < NOTE_ROW_TOL and _bar_kind(u["href"])],
            key=lambda u: u["x"])

        level_groups = underline_levels(row_y)
        items = []
        for n in row_notes:
            digit = digit_of(n["href"])
            items.append({
                "x": n["x"],
                "dash": digit is None,
                "digit": digit,
                "beams": underline_count(n, level_groups),
                "dot": has_symbol("fudian", n),
                "octave": 1 if has_symbol("yingao_gao", n)
                else (-1 if has_symbol("yingao_di", n) else 0),
                "lyrics": ["", ""],
            })

        # 小节：按小节线的 x 切分
        measure_bounds = [b["x"] for b in bars]
        measures, current = [], []
        bi = 0
        for it in items:
            while bi < len(measure_bounds) and it["x"] > measure_bounds[bi]:
                measures.append(current)
                current = []
                bi += 1
            current.append(it)
        if current:
            measures.append(current)
        # 注意：每行最后一根小节线是行尾线（右缘），它后面没有小节，
        # 不能为它补一个小节（否则每行多出一个空小节）。

        # 歌词：本行里 lyric_size 的文本按 y 分组；最多两行（两段词）
        # ─ 间奏注释（“（间奏N小节）”）不是歌词：它在行上方（dy≈+10）或行下方
        # 远处，形状是单个带全角括号的文本。把它当歌词会把整行歌词错位。
        def is_annotation(t):
            return t["text"].startswith("（") or t["text"].startswith("(")

        line_texts = sorted(
            [t for t in song_texts
             if 20.0 < (t["y"] - row_y) < 130.0 and not is_annotation(t)],
            key=lambda t: (t["y"], t["x"]))
        lyric_rows = []
        for token in line_texts:
            if not lyric_rows or abs(token["y"] - lyric_rows[-1][-1]["y"]) > 6.0:
                lyric_rows.append([token])
            else:
                lyric_rows[-1].append(token)
        lyric_rows = [sorted(g, key=lambda t: t["x"]) for g in lyric_rows[:2]]
        while len(lyric_rows) < 2:
            lyric_rows.append([])

        def attach(token):
            """把一个歌词片段挂到它所属的音符上：
            取 x 不大于片段起点 +8 的最后一个音符；若片段排在行首、位于本行
            首音左侧（即跨行延续，如上一行末音拖到行首的 “ser”），返回 -1
            （交由上一行最后一个音承接）。"""
            if items and token["x"] + 8.0 < items[0]["x"] - 6.0:
                return -1
            best = None
            for index, it in enumerate(items):
                if it["x"] - 6.0 <= token["x"] + 8.0:
                    best = index
                else:
                    break
            return best

        carry = [[], []]  # 行首延续：交给上一行最后一个音的 (verse, text) 列表
        for verse, tokens in enumerate(lyric_rows):
            for token in tokens:
                idx = attach(token)
                if idx == -1:
                    carry[verse].append(token)
                elif idx is not None:
                    prev = items[idx]["lyrics"][verse]
                    items[idx]["lyrics"][verse] = prev + token["text"] if prev else token["text"]

        # 连音弧端点（slur_left / slur_right）——本行的与下一行行首的都要看
        def in_row(u, ry):
            return (ry - 60.0) < u["y"] < (ry + 6.0)

        slurs = []
        lefts = sorted([u for u in uses if u["href"] == "slur_left" and in_row(u, row_y)],
                       key=lambda u: u["x"])
        rights = sorted([u for u in uses if u["href"] == "slur_right" and in_row(u, row_y)],
                        key=lambda u: u["x"])
        for left in lefts:
            cand = [r for r in rights if r["x"] > left["x"] and abs(r["y"] - left["y"]) < 8.0]
            if cand:
                right = min(cand, key=lambda r: r["x"])
                rights.remove(right)
                slurs.append({"from_x": left["x"], "to_x": right["x"], "from_row": row_index,
                              "to_row": row_index})
            else:
                # 跨行：左弧在行末，右弧在下一行行首（x 靠左），两弧的 y 差可能 ~100。
                if row_index + 1 < len(rows):
                    nxt_y = rows[row_index + 1]
                    nxt_rights = sorted(
                        [u for u in uses if u["href"] == "slur_right" and in_row(u, nxt_y)
                         and u["x"] < 120.0],
                        key=lambda u: u["x"])
                    if nxt_rights:
                        slurs.append({"from_x": left["x"], "to_x": nxt_rights[0]["x"],
                                      "from_row": row_index, "to_row": row_index + 1})

        systems.append({
            "y": row_y,
            "items": items,
            "measures": measures,
            "bars": bars,
            "slurs": slurs,
            "carry": carry,
            "first_index": None,   # 填好后回填
        })

    # ── 展平为全局音符序列 ──
    notes = []
    measures_meta = []
    note_xs = []
    note_rows = []
    errors = []
    for sys_i, system in enumerate(systems):
        for m_i, measure in enumerate(system["measures"]):
            beats = 0.0
            for it in measure:
                duration = 1.0 / (2 ** it["beams"])
                if it["dot"]:
                    duration *= 1.5
                beats += duration
                notes.append({
                    "d": -1 if it["dash"] else it["digit"],
                    "beams": it["beams"],
                    "dot": it["dot"],
                    "octave": it["octave"],
                    "lyrics": [it["lyrics"][0], it["lyrics"][1]],
                })
                note_xs.append(it["x"])
                note_rows.append(sys_i)
            measures_meta.append({
                "system": sys_i,
                "beats": round(beats, 4),
                "first_note": len(notes) - len(measure) if measure else len(notes),
                "count": len(measure),
            })
            if measure and abs(beats - expected_beats) > 0.011:
                errors.append(f"system {sys_i} measure {m_i}: {beats} 拍")

    # 行首延续（carry）→ 挂到上一行最后一个音符的对应段
    for sys_i, system in enumerate(systems):
        if sys_i == 0:
            continue
        for verse, tokens in enumerate(system["carry"]):
            if not tokens:
                continue
            # 上一行最后一个音符下标
            prev_last = None
            for k in range(len(notes)):
                pass
            # 找上一行最后一个音：从本行首个音符下标往前数到上一行即可
            first_this = None
            for mi in measures_meta:
                if mi["system"] == sys_i:
                    first_this = mi["first_note"]
                    break
            if first_this is None or first_this == 0:
                continue
            prev_last = first_this - 1
            text = "".join(t["text"] for t in tokens)
            cur = notes[prev_last]["lyrics"][verse]
            notes[prev_last]["lyrics"][verse] = (cur + text) if cur else text

    # ── 连音弧 → 音符下标区间 ──
    slurs = []
    # 每个系统的第一个音下标
    sys_first = {}
    for i, m in enumerate(measures_meta):
        sys_first.setdefault(m["system"], measures_meta[i]["first_note"])
    for sys_i, system in enumerate(systems):
        # 本行音符下标范围
        row_idx = [i for i, r in enumerate(note_rows) if r == sys_i]
        if not row_idx:
            continue

        def nearest(target_x, row_no, tol=14.0):
            best, best_d = None, 1e9
            for k in range(len(notes)):
                if note_rows[k] != row_no:
                    continue
                d = abs(note_xs[k] - target_x)
                if d < best_d:
                    best, best_d = k, d
            return best if (best is not None and best_d <= tol) else None

        for slur in system["slurs"]:
            a = nearest(slur["from_x"], slur["from_row"])
            b = nearest(slur["to_x"], slur["to_row"])
            if a is None or b is None or b <= a:
                continue
            # 弧的两端通常跨 2 个以上音符；单音端点（同音）忽略
            if b == a:
                continue
            slurs.append({"from": a, "to": b})

    # 贝塞尔画法的弧（<path stroke-linecap="round">）：两端 x 都在同一条谱行上，
    # 弧的 y 在行上方（~10-40px）。按 y 找行、按 x 最近音配对。
    for arc in arc_paths:
        # 弧的 y 在行上方：找最接近、且位于弧下方的行
        cand_rows = [i for i, y in enumerate(rows) if 0.0 < (y - arc["y1"]) < 45.0]
        if not cand_rows:
            continue
        row_no = min(cand_rows, key=lambda i: rows[i] - arc["y1"])
        a = b = None
        best_a, best_b = 1e9, 1e9
        for k in range(len(notes)):
            if note_rows[k] != row_no:
                continue
            da = abs(note_xs[k] - arc["x1"])
            db = abs(note_xs[k] - arc["x2"])
            if da < best_a:
                best_a, a = da, k
            if db < best_b:
                best_b, b = db, k
        if a is None or b is None or b <= a:
            continue
        if best_a > 14.0 or best_b > 14.0:
            continue
        slurs.append({"from": a, "to": b})

    # 去重（同一对端点只留一条）并按起点排序
    seen = set()
    uniq = []
    for s in sorted(slurs, key=lambda s: (s["from"], s["to"])):
        key = (s["from"], s["to"])
        if key in seen:
            continue
        seen.add(key)
        uniq.append(s)
    slurs = uniq

    # ── 反复记号与结尾括号 ──
    #
    # 几何约定（从站点 SVG 实测）：
    #   · 行内 bars 按 x 升序，`bars[k]` 是**第 k 个小节的右缘**（行尾那根是行尾线）；
    #   · 小节 k 覆盖 x ∈ (bars[k-1], bars[k]]；
    #   · `|:` / `:|` 两根记号线画在某根 bar 的位置上：`|:` = 该 bar 右侧开始新段，
    #     `:|` = 该 bar 左侧小节是段末；
    #   · 结尾括号的横线 x1/x2 也压在小节右缘上：x1 = 该 run 前一个小节的右缘
    #     （= run 首小节左缘），x2 = run 末小节的右缘。

    def row_measures(sys_i):
        return [i for i, m in enumerate(measures_meta) if m["system"] == sys_i]

    def bar_index_near(sys_i, x, tol=16.0):
        bars = systems[sys_i]["bars"]
        if not bars:
            return None
        k = min(range(len(bars)), key=lambda i: abs(bars[i]["x"] - x))
        return k if abs(bars[k]["x"] - x) <= tol else None

    def measure_ending_at_bar(sys_i, bar_x):
        """右缘压在该 bar 上的小节（该 bar 左侧那个小节）。"""
        k = bar_index_near(sys_i, bar_x)
        if k is None:
            return None
        rows_m = row_measures(sys_i)
        return rows_m[k] if k < len(rows_m) else None

    # 反复记号 → 应用侧的语义（见 `score.cpp` 的 `repeat_spans`）：
    #   · `repeat_from`：反复段首小节，值 = 自己的小节索引；
    #   · `repeat_to`  ：反复段末小节，值 = **段首小节索引**（不是自己！）；
    #   · `:|` 前没有配对的 `|:` → 从曲首反复（repeat_to = 0）。
    open_starts = []
    for sys_i, system in enumerate(systems):
        for b in system["bars"]:
            if b["kind"] == "repeat_begin":
                m = measure_ending_at_bar(sys_i, b["x"])
                if m is not None and m + 1 < len(measures_meta):
                    measures_meta[m + 1]["repeat_from"] = m + 1
                    open_starts.append(m + 1)
            elif b["kind"] == "repeat_end":
                m = measure_ending_at_bar(sys_i, b["x"])
                if m is None:
                    continue
                begin = open_starts.pop() if open_starts else 0
                measures_meta[m]["repeat_to"] = begin

    # 结尾括号：stroke-dasharray="" 且较长的横线（含左右竖线），配合字号最小的编号文本
    brackets = []
    for ln in lines:
        if abs(ln["y1"] - ln["y2"]) > 0.5:
            continue
        if ln["dash"] != "":
            continue
        if (ln["x2"] - ln["x1"]) < 30.0:
            continue
        # 归到哪一行：横线在行上方 15~45px
        ry = None
        for i, y in enumerate(rows):
            if y - 45.0 < ln["y1"] < y - 5.0:
                ry = i
                break
        if ry is None:
            continue
        brackets.append({"row": ry, "x1": ln["x1"], "x2": ln["x2"], "y": ln["y1"]})

    # 每个 bracket → 覆盖的 measure 区间与编号
    bracket_spans = []
    for br in brackets:
        rows_m = row_measures(br["row"])
        if not rows_m:
            continue
        bars = systems[br["row"]]["bars"]
        if not bars:
            continue
        # 起点：x1 压在某根 bar（= 该 run 前一小节的右缘）→ run 从下一小节开始；
        # x1 在行首（远小于第一根 bar）→ run 从本行第一小节开始。
        k = bar_index_near(br["row"], br["x1"])
        if k is None:
            start = rows_m[0] if br["x1"] < bars[0]["x"] else (rows_m[-1] if br["x1"] > bars[-1]["x"] else None)
            if start is None:
                continue
        else:
            start = rows_m[k] + 1 if k + 1 < len(rows_m) else None
            if start is None:
                # 括号起点压在本行最后一根 bar 上 → 跨行：从下一行首小节开始
                nxt = [i for i, m in enumerate(measures_meta) if m["system"] == br["row"] + 1]
                if not nxt:
                    continue
                start = nxt[0]
        # 终点：x2 压在某根 bar（= run 末小节的右缘）
        k2 = bar_index_near(br["row"], br["x2"])
        if k2 is not None:
            end = rows_m[k2] if k2 < len(rows_m) else rows_m[-1]
            # x2 可能是下一行行首的竖线/行尾线 → 回落到本行最后一个小节
            if k2 >= len(rows_m):
                end = rows_m[-1]
        else:
            end = rows_m[-1]
        if end < start:
            end = start
        # 编号：横线左端附近的结束编号文本（字号最小的那块）
        number = None
        for t in ending_texts:
            if abs(t["y"] - br["y"]) < 24.0 and -8.0 <= (t["x"] - br["x1"]) <= 36.0:
                if t["text"].isdigit():
                    number = int(t["text"])
                    break
        bracket_spans.append({"first": start, "last": end, "number": number})

    # 编号沿用：没带数字的横线是上一结尾的延续（跨行）
    bracket_spans.sort(key=lambda b: (b["first"], b["last"]))
    last_number = 0
    for span in bracket_spans:
        if span["number"] is None:
            span["number"] = last_number
        else:
            last_number = span["number"]
        for mi in range(span["first"], min(span["last"], len(measures_meta) - 1) + 1):
            measures_meta[mi]["ending_number"] = span["number"]

    # 结尾括号跨多行时，渲染器只在首尾两行画横线（中间行无横线）→ 同一编号、
    # 区间相邻的括号归并为一段连续区间（否则中间的“结尾”小节会被漏标）。
    # 归并只在“中间没有新反复起点”时做：不同反复段的 1./2. 编号是重用的。
    repeat_starts = sorted(i for i, m in enumerate(measures_meta) if m.get("repeat_from") is not None)
    ending_groups = []
    for mi in range(len(measures_meta)):
        num = measures_meta[mi].get("ending_number")
        if not num:
            continue
        if ending_groups and ending_groups[-1]["number"] == num \
                and ending_groups[-1]["last"] + 1 == mi:
            ending_groups[-1]["last"] = mi
        else:
            ending_groups.append({"first": mi, "last": mi, "number": num})
    # 同一编号的两个 group 如果之间没有新的 repeat_from → 归并（跨行的延续）
    merged_groups = []
    for g in ending_groups:
        if merged_groups and merged_groups[-1]["number"] == g["number"]:
            between = [r for r in repeat_starts if merged_groups[-1]["last"] < r <= g["first"]]
            if not between:
                merged_groups[-1]["last"] = g["last"]
                continue
        merged_groups.append(dict(g))
    ending_groups = merged_groups
    # 把归并后的区阓回写到 measures
    for g in ending_groups:
        for mi in range(g["first"], g["last"] + 1):
            measures_meta[mi]["ending_number"] = g["number"]

    # 由 ending group 设定 first_ending_from / first_ending_end（仅第 1 结尾）
    for g in ending_groups:
        if g["number"] == 1:
            measures_meta[g["first"]]["first_ending_from"] = g["first"]
            measures_meta[g["last"]]["first_ending_end"] = g["last"]

    # `repeat_to` 的语义（见 `score.cpp::repeat_spans` / `performance_measure_order`）：
    #   · 没有 1./2. 结尾：= `:|` 所在小节；
    #   · 有 1./2. 结尾：= **第二结尾的末小节**（演奏时第一遍走 1. 回到段首，
    #     第二遍跳过 1. 直接进 2.）。
    for i, m in enumerate(measures_meta):
        if m.get("repeat_to") is None:
            continue
        num = m.get("ending_number", 0)
        if num == 1:
            # 找同一段里紧接着的 ending 2 group
            g2 = None
            for g in ending_groups:
                if g["number"] == 2 and g["first"] > i:
                    g2 = g
                    break
            if g2 is not None:
                measures_meta[g2["last"]]["repeat_to"] = m["repeat_to"]
                m["repeat_to"] = None
        if measures_meta[i].get("repeat_to") is None:
            measures_meta[i].pop("repeat_to", None)

    # 没有 `|:` 但存在 `:|` 的反复段：从曲首反复（简谱惯例）
    has_repeat_end = any(m.get("repeat_to") is not None for m in measures_meta)
    has_repeat_from = any(m.get("repeat_from") is not None for m in measures_meta)
    if has_repeat_end and not has_repeat_from:
        measures_meta[0]["repeat_from"] = 0

    # 补：带第一结尾的重复段需要 repeat_to 落在第一结尾末尾 → 已由 `:|` 给到已处理。
    #   `repeat_to` 字段语义（`score.cpp::repeat_spans`）：
    #     `measure.repeat_to >= 0` 表示“本小节是某反复段的段末”；值本身不用作段首（
    #     段首由 `repeat_from` 的同小节位置给出）。这里写段首索引，便于阅读，
    #     并恰好与 `repeat_spans` 的 `span.from_measure` 一致。

    # 清理辅助字段（如果存在）：不写入最终 JSON
    for m in measures_meta:
        if m.get("repeat_from") is None:
            m.pop("repeat_from", None)

    # ── 元信息 ──
    meta = {
        "title": ctx.get("song_name") or "未命名",
        "subtitle": ctx.get("alias_name") or "",
        "composer": ctx.get("music_composer") or "",
        "arranger": (ctx.get("nickname") or "") + (" 制谱" if ctx.get("nickname") else ""),
        "source": f"https://www.kuaiyuepu.com/jianpu/{ctx.get('song_uuid', '')}.html"
        if ctx.get("song_uuid") else "",
        "tag": ctx.get("tags") or "",
        "keynote": ctx.get("keynote") or "1=C",
    }

    if meta_override:
        meta.update({k: v for k, v in meta_override.items()
                     if k not in ("timeSignature", "bpm", "rhythm")})

    return {
        "title": meta["title"],
        "subtitle": meta["subtitle"],
        "composer": meta["composer"],
        "arranger": meta["arranger"],
        "source": meta["source"],
        "tag": meta["tag"],
        "keynote": meta["keynote"],
        "timeSignature": time_signature,
        "bpm": 72,
        "systems": len(systems),
        "measures": measures_meta,
        "slurs": slurs if slurs else derive_slurs_from_lyrics(notes),
        "notes": notes,
    }, errors


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        sys.exit(2)
    page_path, out_path = args[0], args[1]
    meta_path = None
    ctx_path = None
    if "--meta" in args:
        meta_path = args[args.index("--meta") + 1]
    if "--ctx" in args:
        ctx_path = args[args.index("--ctx") + 1]
    html = open(page_path, encoding="utf-8", errors="replace").read()
    meta_override = None
    if meta_path:
        meta_override = json.loads(open(meta_path, encoding="utf-8").read())
    ctx = json.loads(open(ctx_path, encoding="utf-8").read()) if ctx_path else None
    score, errors = extract(html, meta_override, ctx)
    if meta_override and "bpm" in meta_override:
        score["bpm"] = meta_override["bpm"]
    if meta_override and "timeSignature" in meta_override:
        score["timeSignature"] = meta_override["timeSignature"]
    with open(out_path, "w", encoding="utf-8") as handle:
        json.dump(score, handle, ensure_ascii=False, indent=1)
    print(f"小节 {len(score['measures'])} 个，音符 {len(score['notes'])} 个，"
          f"系统 {score['systems']} 行，连音弧 {len(score['slurs'])} 个")
    if errors:
        print("拍数异常：")
        for e in errors:
            print("  ", e)
    else:
        print("每小节拍数全部 = 拍号分子 ✓")


if __name__ == "__main__":
    main()
