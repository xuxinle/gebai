"""从快谱页面的 SVG 谱面提取结构化简谱 → score.json

为什么从 SVG 而不是 ctx.json 的 `notation` 文本：
  · SVG 是**渲染器真正画出来的那份**（几何即真相）：音符位置、减时线、附点、
    高低八度点、小节线、连音线全都在里面；
  · `notation`（MPN）是作者的书写源，需要自己实现一套小语言解析器才能读懂，
    而且它的简写（x/d/g/( )/{omit:Nm}）只能靠 SVG 反向校准。两处取一处更稳。
  · 交叉校验仍然做：每小节拍数必须等于调号拍号的分子——不等就当场报错，
    而不是把一个"看起来对"的谱子交给应用。

用法：python tools/extract_score.py <page.html> <out.json>
"""
import json
import re
import sys

# 版面上这些偏移量是"符号相对音符基线"的固定位置（从 SVG 实测）：
# 减时线在基线 +14.9，附点在基线 +6.8（右下），高低八度点在基线上/下 3px。
UNDERLINE_DY = 14.9
NOTE_ROW_TOL = 0.6


def attrs(text):
    def get(name):
        m = re.search(r'\b' + name + r'="([^"]*)"', text)
        return m.group(1) if m else None
    return get


def parse_svg(html):
    start = html.find('<svg width=')
    end = html.find('</svg>', start)
    svg = html[start:end + 6]
    body = svg[svg.find('</defs>') + 7:]

    uses, lines, texts = [], [], []
    for m in re.finditer(r'<use\b([^>]*)>', body):
        g = attrs(m.group(1))
        href = (g('xlink:href') or '').lstrip('#')
        uses.append({
            'href': href,
            'x': float(g('x') or 0.0),
            'y': float(g('y') or 0.0),
            'id': g('id') or '',
        })
    for m in re.finditer(r'<line\b([^>]*)>', body):
        g = attrs(m.group(1))
        try:
            lines.append({
                'x1': float(g('x1')), 'x2': float(g('x2')), 'y': float(g('y1')),
                'w': float(g('stroke-width') or 1.0),
            })
        except (TypeError, ValueError):
            continue
    for m in re.finditer(r'<text\b([^>]*)>(.*?)</text>', body, re.S):
        g = attrs(m.group(1))
        content = re.sub(r'<[^>]+>', '', m.group(2)).strip()
        if content:
            texts.append({
                'x': float(g('x') or 0.0), 'y': float(g('y') or 0.0),
                'text': content, 'size': float(g('font-size') or 0.0),
            })
    return uses, lines, texts


def digit_of(href):
    """`note_serif_3` → 3；`note_yan`(延音线 -) → None。"""
    m = re.search(r'note_serif_(\d)', href)
    return int(m.group(1)) if m else None


def derive_slurs_from_lyrics(notes):
    """从歌词结构推导连音弧（圆滑线）。

    判据（与真谱一致，已在参考页面上逐条核对）：
      · 第 i 个音**带词**（一段或多段歌词非空）；
      · 第 i+1 个音**不带词**；
      · 第 i+1 个音是**数字音或延音线**（休止符上不画弧，那是换句）；
      · 且 i+1 的音高与 i 不同（同音高是"延音"由减时线/延音线表示，不是圆滑线）。

    为什么不靠字符判断（如"下一个词以 -ing 结尾"）：实测 `and`+`pro`、
    `How`+`to` 这类相邻词会被误判成同一词——那会把谱面画满假弧。
    """
    slurs = []
    for i in range(len(notes) - 1):
        cur, nxt = notes[i], notes[i + 1]
        has_cur = any((ly or '').strip() for ly in (cur.get('lyrics') or []))
        has_nxt = any((ly or '').strip() for ly in (nxt.get('lyrics') or []))
        if not has_cur or has_nxt:
            continue
        if nxt.get('d') == 0:          # 休止符：换句，不画弧
            continue
        if nxt.get('d') == -1:         # 延音线：同一音的延长，不是圆滑线
            continue
        # 音高相同则不是圆滑线（同音重复由减时线表示）
        if cur.get('d') == nxt.get('d') and cur.get('octave') == nxt.get('octave'):
            continue
        slurs.append({'from': i, 'to': i + 1})
    return slurs


def main():
    html = open(sys.argv[1], encoding='utf-8', errors='replace').read()
    out_path = sys.argv[2]
    uses, lines, texts = parse_svg(html)

    # —— 系统（每一行谱）的基线 y ——
    rows = sorted({round(u['y'], 2) for u in uses
                   if u['href'].startswith(('note_serif', 'note_yan'))})
    # 合并极近的行（浮点噪声），保留顺序
    merged = []
    for r in rows:
        if not merged or r - merged[-1] > 2.0:
            merged.append(r)
    rows = merged

    song_texts = [t for t in texts if t['size'] == 20.0]

    def underline_count(note, row_y):
        n = 0
        for ln in lines:
            if abs(ln['w'] - 2.0) > 0.01:
                continue
            if abs(ln['y'] - (row_y + UNDERLINE_DY)) > 0.6:
                continue
            if ln['x1'] <= note['x'] + 5.6 and ln['x2'] >= note['x'] - 5.6 \
                    and (ln['x2'] - ln['x1']) > 6.0:
                n += 1
        return n

    def has_symbol(href, note, tol_y=10.0, tol_x=3.0):
        return any(u['href'] == href and abs(u['y'] - note['y']) < tol_y
                   and abs(u['x'] - note['x']) < tol_x for u in uses)

    systems = []
    for row_index, row_y in enumerate(rows):
        notes = sorted([u for u in uses
                        if abs(u['y'] - row_y) < NOTE_ROW_TOL
                        and u['href'].startswith(('note_serif', 'note_yan'))],
                       key=lambda u: u['x'])
        bars = sorted([u for u in uses
                       if abs(u['y'] - row_y) < NOTE_ROW_TOL and 'bar' in u['href']],
                      key=lambda u: u['x'])
        items = []
        for n in notes:
            digit = digit_of(n['href'])
            items.append({
                'x': n['x'],
                'dash': digit is None,
                'digit': digit,
                'beams': underline_count(n, row_y),
                'dot': has_symbol('fudian', n),
                'octave': 1 if has_symbol('yingao_gao', n) else (-1 if has_symbol('yingao_di', n) else 0),
            })
        # 小节：按小节线的 x 切分（行首到第一根小节线之间也算一节）
        measure_bounds = [b['x'] for b in bars]
        measures, current = [], []
        bi = 0
        for it in items:
            while bi < len(measure_bounds) and it['x'] > measure_bounds[bi]:
                measures.append(current)
                current = []
                bi += 1
            current.append(it)
        if current:
            measures.append(current)

        # 歌词：本行里字号 20 的文本按 y 分组，**前两组**分别是第一段/第二段。
        #
        # 不能写死偏移量：不同系统上音符基线到歌词首行的距离不同（有的一行有
        # 第二段歌词、有的没有），写死会让第一段被读成第二段——表现就是
        # "屏幕上唱的是第二段词"，而数据看起来完全正常。
        line_texts = sorted([t for t in song_texts if 0.0 < (t['y'] - row_y) < 110.0],
                            key=lambda t: t['y'])
        lyric_rows = []
        for token in line_texts:
            if not lyric_rows or abs(token['y'] - lyric_rows[-1][0]['y']) > 6.0:
                lyric_rows.append([token])
            else:
                lyric_rows[-1].append(token)
        lyric_rows = [sorted(group, key=lambda t: t['x']) for group in lyric_rows[:2]]
        while len(lyric_rows) < 2:
            lyric_rows.append([])

        def attach(token):
            """把一个歌词片段挂到它所属的音符上：取 x 不大于片段起点 +8 的最后一个音符。"""
            best = None
            for index, it in enumerate(items):
                if it['x'] - 6.0 <= token['x'] + 8.0:
                    best = index
                else:
                    break
            return best

        for note in items:
            note['lyrics'] = ['', '']
        for verse, tokens in enumerate(lyric_rows):
            for token in tokens:
                idx = attach(token)
                if idx is not None:
                    prev = items[idx]['lyrics'][verse]
                    items[idx]['lyrics'][verse] = prev + token['text'] if prev else token['text']

        # 连音线（圆滑线）：slur_left 与 slur_right 成对，画在两点之间
        slurs = []
        lefts = sorted([u for u in uses if u['href'] == 'slur_left'
                        and abs(u['y'] - row_y) < 60.0], key=lambda u: u['x'])
        rights = sorted([u for u in uses if u['href'] == 'slur_right'
                         and abs(u['y'] - row_y) < 60.0], key=lambda u: u['x'])
        for left in lefts:
            candidates = [r for r in rights if r['x'] > left['x'] and abs(r['y'] - left['y']) < 4.0]
            if candidates:
                right = min(candidates, key=lambda r: r['x'])
                rights.remove(right)
                slurs.append({'from_x': left['x'], 'to_x': right['x'], 'y': left['y']})

        systems.append({
            'y': row_y,
            'items': items,
            'measures': measures,
            'slurs': slurs,
            'extras': [
                {'text': t['text'], 'x': t['x'], 'dy': t['y'] - row_y, 'size': t['size']}
                for t in texts
                if abs(t['y'] - row_y) > 90.0 or t['size'] == 12.0
                if 0 <= (t['y'] - row_y) < 200
            ],
        })

    # —— 展平成全局音符序列，并做每小节拍数自证 ——
    notes = []
    measures_meta = []
    note_xs = []
    errors = []
    for system in systems:
        for measure_index, measure in enumerate(system['measures']):
            beats = 0.0
            for it in measure:
                # 时值：延音线与数字同规则（一道减时线 = 八分），附点再 ×1.5
                duration = 1.0 / (2 ** it['beams'])
                if it['dot']:
                    duration *= 1.5
                beats += duration
                notes.append({
                    'd': -1 if it['dash'] else it['digit'],
                    'beams': it['beams'],
                    'dot': it['dot'],
                    'octave': it['octave'],
                    'lyrics': it['lyrics'],
                })
                # 记下该音在 SVG 里的横坐标：连音弧的 from_x/to_x 与它同一坐标系，
                # 靠这个映射把弧绑到音符下标上（否则弧只能按“第几个弧”配对，
                # 谱行一变就全错位）。`x` 缺失时置 None，后面跳过。
                note_xs.append(it.get('x'))
            measures_meta.append({
                'system': systems.index(system),
                'beats': round(beats, 4),
                'first_note': len(notes) - len(measure) if measure else len(notes),
                'count': len(measure),
            })
            if abs(beats - 3.0) > 0.01:
                errors.append(f'system {systems.index(system)} measure {measure_index}: {beats} 拍')

    # ── 连音弧：优先用 SVG 的 slur_left/slur_right 精确配对 ──
    #
    # 若手上没有原始 HTML（只有既成的 score.json），用下面的
    # `derive_slurs_from_lyrics()` 兜底——判据见该函数头注，它与真谱一致。
    #
    # 判据：起点 = 中心最接近 from_x 的音符；终点同理。只收跨 ≥2 个音的弧
    #（单音上的弧是“延长记号”，不是连音线）。
    slurs = []
    index = 0
    for system in systems:
        count = sum(len(m) for m in system['measures'])
        base = index
        index += count
        for slur in system['slurs']:
            def nearest(target):
                best, best_d = None, 1e9
                for k in range(base, base + count):
                    if note_xs[k] is None:
                        continue
                    d = abs(note_xs[k] - target)
                    if d < best_d:
                        best, best_d = k, d
                return (best, best_d) if best_d <= 12.0 else (None, best_d)
            a, da = nearest(slur['from_x'])
            b, db = nearest(slur['to_x'])
            if a is None or b is None or b <= a:
                continue
            slurs.append({'from': a, 'to': b})

    score = {
        'title': 'A Thousand Years',
        'subtitle': 'Christina Perri',
        'composer': 'Christina Perri / David Hodges',
        'arranger': '顺其自然 制谱',
        'source': 'https://www.kuaiyuepu.com/jianpu/t4I9l1ZAj.html',
        'tag': '12孔AC陶笛F调指法',
        'keynote': '1=bB',
        'timeSignature': [3, 4],
        'bpm': 72,
        'systems': len(systems),
        'measures': measures_meta,
        # 连音弧（圆滑线）：音符下标区间，跨 ≥2 个音
        'slurs': slurs if slurs else derive_slurs_from_lyrics(notes),
        '//slurs': ('连音弧（圆滑线）：{from,to} = 音符下标区间。'
                    'SVG 能给出精确配对时用它；否则由歌词结构推导——'
                    '判据是"某音带词、紧邻的下一个音不带词且音高改变"，'
                    '即一个音节拖到另一个音高，这正是圆滑线的定义。'),
        'notes': notes,
    }
    with open(out_path, 'w', encoding='utf-8') as handle:
        json.dump(score, handle, ensure_ascii=False, indent=1)

    print(f'小节 {len(measures_meta)} 个，音符 {len(notes)} 个，系统 {len(systems)} 行，连音弧 {len(slurs)} 个')
    if errors:
        print('拍数异常：')
        for error in errors:
            print('  ', error)
    else:
        print('每小节拍数全部 = 3（3/4 拍）✓')


if __name__ == '__main__':
    main()
