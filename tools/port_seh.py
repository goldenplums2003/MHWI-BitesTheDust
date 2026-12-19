"""把 MSVC 的 __try/__except 改写成 probe::Try（src/safe_probe.h）。

    __try { BODY } __except (FILTER) { HANDLER }
 →  if (!probe::Try([&]() { BODY })) { HANDLER }

只处理 FILTER 是 EXCEPTION_EXECUTE_HANDLER 的；BODY 里有 return / break / continue / goto
（会跳出 __try 的）不改，打印出来手动处理。用法：python -I port_seh.py 文件... [--write]
"""
import re
import sys


def skip_ws_comments(s, i):
    while i < len(s):
        if s[i].isspace():
            i += 1
        elif s.startswith('//', i):
            j = s.find('\n', i)
            i = len(s) if j < 0 else j + 1
        elif s.startswith('/*', i):
            j = s.find('*/', i)
            i = len(s) if j < 0 else j + 2
        else:
            break
    return i


def match_brace(s, i):
    """s[i] == '{'，返回匹配的 '}' 的下标。跳过字符串、字符、注释。"""
    depth = 0
    n = len(s)
    while i < n:
        c = s[i]
        if s.startswith('//', i):
            i = s.find('\n', i)
            if i < 0:
                return -1
            continue
        if s.startswith('/*', i):
            i = s.find('*/', i) + 2
            continue
        if c in '"\'':
            q = c
            i += 1
            while i < n and s[i] != q:
                i += 2 if s[i] == '\\' else 1
            i += 1
            continue
        if c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def escapes(body):
    """BODY 里会跳出 __try 的语句（嵌套 lambda 里的 return 不算，但这里不细分，一律报出来）。"""
    code = re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"', '', body, flags=re.S)
    found = []
    for kw in ('return', 'goto'):
        if re.search(r'\b%s\b' % kw, code):
            found.append(kw)
    # break/continue 只有不在 BODY 自己的循环/switch 里才会跳出；粗查：BODY 里没有循环却有 break
    has_loop = re.search(r'\b(for|while|do|switch)\b', code)
    for kw in ('break', 'continue'):
        if re.search(r'\b%s\b' % kw, code) and not has_loop:
            found.append(kw)
    return found


def port(text, path):
    out = []
    pos = 0
    changed = 0
    manual = []
    for m in re.finditer(r'\b__try\b', text):
        if m.start() < pos:
            continue
        i = skip_ws_comments(text, m.end())
        if i >= len(text) or text[i] != '{':
            continue
        body_end = match_brace(text, i)
        j = skip_ws_comments(text, body_end + 1)
        em = re.compile(r'__except\s*\(\s*([^)]*?)\s*\)').match(text, j)
        line = text.count('\n', 0, m.start()) + 1
        if not em:
            manual.append((line, 'no __except'))
            continue
        filt = em.group(1)
        k = skip_ws_comments(text, em.end())
        if filt != 'EXCEPTION_EXECUTE_HANDLER' or text[k] != '{':
            manual.append((line, 'filter: ' + filt))
            continue
        h_end = match_brace(text, k)
        body = text[i + 1:body_end]
        esc = escapes(body)
        if esc:
            manual.append((line, 'body has ' + '/'.join(esc)))
            continue
        handler = text[k + 1:h_end]
        out.append(text[pos:m.start()])
        out.append('if (!probe::Try([&]() {' + body + '})) {' + handler + '}')
        pos = h_end + 1
        changed += 1
    out.append(text[pos:])
    return ''.join(out), changed, manual


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    write = '--write' in sys.argv
    for path in args:
        with open(path, encoding='utf-8') as f:
            text = f.read()
        new, changed, manual = port(text, path)
        if changed and '"safe_probe.h"' not in new:
            # 加在第一个 #include 之前
            idx = new.find('#include')
            new = new[:idx] + '#include "safe_probe.h"\n' + new[idx:]
        print('%s: 改写 %d 处，需手动 %d 处' % (path, changed, len(manual)))
        for line, why in manual:
            print('    第 %d 行：%s' % (line, why))
        if write and changed:
            with open(path, 'w', encoding='utf-8', newline='') as f:
                f.write(new)


if __name__ == '__main__':
    main()
