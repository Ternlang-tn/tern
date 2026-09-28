#!/usr/bin/env python3
"""Build the documentation website from docs/*.md: static HTML, no dependencies.

    python3 tools/build_docs.py                 write build/site/ (open build/site/index.html)
    python3 tools/build_docs.py -o DIR          write somewhere else
    python3 tools/build_docs.py --check         fail on broken links between pages or anchors

docs/_nav.md sets the sidebar and page order. Markdown support is the subset the docs
use: headings, paragraphs, lists (nested), tables, fenced code, block quotes, rules,
and inline code, links, bold, and italics. Anchors follow GitHub's rules, so the same
links work on GitHub and on the site. Search runs in the browser from search.js (a
script rather than JSON, so the site also works from file://).
"""
import html
import json
import os
import re
import shutil
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOCS = os.path.join(ROOT, 'docs')

# ============================================================== Tern syntax highlighting

KEYWORDS = {'and', 'break', 'continue', 'do', 'elif', 'else', 'enum', 'export', 'extern', 'false', 'fn', 'for',
            'from', 'if', 'import', 'in', 'mut', 'not', 'null', 'or', 'parallel', 'pass', 'return', 'struct',
            'take', 'true', 'while', 'match'}
TYPES = {'int', 'float', 'bool', 'str', 'ptr', 'void'}
TOKEN = re.compile(r'''
    (?P<comment>\#[^\n]*)
  | (?P<string>f?"(?:\\.|[^"\\\n])*"?)
  | (?P<number>\b\d[\d_]*(?:\.\d+)?\b)
  | (?P<name>[A-Za-z_]\w*)
  | (?P<op>->|==|!=|<=|>=|\.\.|[-+*/%<>=&])
  | (?P<other>.)
''', re.X | re.S)


def highlight_tern(code):
    out = []
    for m in TOKEN.finditer(code):
        kind, text = m.lastgroup, m.group()
        esc = html.escape(text, quote=False)
        if kind == 'comment':
            out.append(f'<span class="c">{esc}</span>')
        elif kind == 'string':
            out.append(f'<span class="s">{esc}</span>')
        elif kind == 'number':
            out.append(f'<span class="n">{esc}</span>')
        elif kind == 'name':
            after = code[m.end():m.end() + 1]
            if text in KEYWORDS:
                out.append(f'<span class="k">{esc}</span>')
            elif text in TYPES or text[0].isupper():
                out.append(f'<span class="t">{esc}</span>')
            elif after == '(':
                out.append(f'<span class="f">{esc}</span>')
            else:
                out.append(esc)
        elif kind == 'op':
            out.append(f'<span class="o">{esc}</span>')
        else:
            out.append(esc)
    return ''.join(out)


def highlight_shell(code):
    lines = []
    for line in code.split('\n'):
        m = re.match(r'^(\s*)([^#]*?)(\s*#.*)?$', line)
        body = html.escape(m.group(2), quote=False)
        body = re.sub(r'^(python3|\./\w+|curl|brew|xcode-select|wasmtime|node|clang|cc)\b',
                      r'<span class="k">\1</span>', body)
        lines.append(m.group(1) + body + (f'<span class="c">{html.escape(m.group(3), quote=False)}</span>'
                                          if m.group(3) else ''))
    return '\n'.join(lines)


# ============================================================== markdown

def slug(text, used):
    """GitHub's anchor rules: lowercase, drop punctuation, spaces to hyphens, dedupe with -1, -2."""
    s = re.sub(r'<[^>]+>', '', text).strip().lower()
    s = re.sub(r'[^\w\- ]', '', s).replace(' ', '-')
    base, n = s, 1
    while s in used:
        s = f"{base}-{n}"
        n += 1
    used.add(s)
    return s


def inline(text, link_fix):
    """Inline markdown -> HTML. Code spans are protected from the other rules."""
    spans = []

    def keep(h):
        spans.append(h)
        return f"\x00{len(spans) - 1}\x00"

    text = re.sub(r'(`+)(.+?)\1', lambda m: keep(f"<code>{html.escape(m.group(2).strip(), quote=False)}</code>"),
                  text)
    text = html.escape(text, quote=False)
    text = re.sub(r'\[([^\]]+)\]\(([^)\s]+)\)',
                  lambda m: keep(f'<a href="{html.escape(link_fix(m.group(2)))}">{m.group(1)}</a>'), text)
    text = re.sub(r'\*\*(.+?)\*\*', r'<strong>\1</strong>', text)
    text = re.sub(r'(?<![\w*])\*(?!\s)(.+?)(?<!\s)\*(?![\w*])', r'<em>\1</em>', text)
    text = re.sub(r'(?<!\w)_(?!\s)([^_]+?)(?<!\s)_(?!\w)', r'<em>\1</em>', text)
    while '\x00' in text:
        text = re.sub(r'\x00(\d+)\x00', lambda m: spans[int(m.group(1))], text)
    return text


LABELS = {'output': 'Output', 'error': 'Compiler output', 'tern error': 'Does not compile',
          'tern check': 'Compiles (not run here)'}


def code_block(info, code):
    info = info.strip()
    lang = info.split()[0] if info else ''
    if lang == 'tern':
        body = highlight_tern(code)
    elif lang in ('sh', 'bash', 'shell') or (lang == 'text' and re.match(r'\s*(python3|\./|curl|brew)\b', code)):
        body = highlight_shell(code)
    else:
        body = html.escape(code, quote=False)
    cls = {'output': 'out', 'error': 'err', 'tern error': 'bad'}.get(info, 'code')
    label = LABELS.get(info, '')
    copy = '' if cls in ('out', 'err') else '<button class="copy" aria-label="Copy code">Copy</button>'
    head = f'<div class="label">{label}</div>' if label else ''
    return f'<div class="block {cls}">{head}{copy}<pre><code>{body}</code></pre></div>'


def render(md, link_fix):
    """-> (html, [(level, text, anchor)])"""
    lines = md.split('\n')
    out, toc, used = [], [], set()
    i = 0

    def para(buf):
        if buf:
            out.append(f"<p>{inline(' '.join(l.strip() for l in buf), link_fix)}</p>")

    def list_block(start):
        """Collect a list (and everything indented under it) starting at lines[start]."""
        j = start
        items = []
        indent = len(lines[start]) - len(lines[start].lstrip())
        ordered = bool(re.match(r'\s*\d+\.\s', lines[start]))
        while j < len(lines):
            line = lines[j]
            m = re.match(r'^(\s*)([-*]|\d+\.)\s+(.*)$', line)
            if m and len(m.group(1)) == indent:
                items.append([m.group(3)])
                j += 1
                continue
            if not line.strip():
                nxt = lines[j + 1] if j + 1 < len(lines) else ''
                if nxt.strip() and len(nxt) - len(nxt.lstrip()) > indent:
                    items[-1].append('')
                    j += 1
                    continue
                if re.match(r'^\s*([-*]|\d+\.)\s', nxt) and len(nxt) - len(nxt.lstrip()) == indent:
                    j += 1
                    continue
                break
            if len(line) - len(line.lstrip()) > indent:
                items[-1].append(line[indent + 2:] if line[:indent + 2].strip() == '' else line.strip())
                j += 1
                continue
            break
        tag = 'ol' if ordered else 'ul'
        parts = []
        for item in items:
            body, _ = render('\n'.join(item), link_fix)
            if body.startswith('<p>') and body.count('<p>') == 1 and body.endswith('</p>'):
                body = body[3:-4]
            parts.append(f"<li>{body}</li>")
        return f"<{tag}>{''.join(parts)}</{tag}>", j

    buf = []
    while i < len(lines):
        line = lines[i]
        fence = re.match(r'^(\s*)```(.*)$', line)
        if fence:
            para(buf)
            buf = []
            ind = len(fence.group(1))
            j = i + 1
            code = []
            while j < len(lines) and not re.match(r'^\s*```\s*$', lines[j]):
                code.append(lines[j][ind:] if lines[j][:ind].strip() == '' else lines[j])
                j += 1
            out.append(code_block(fence.group(2), '\n'.join(code)))
            i = j + 1
            continue
        h = re.match(r'^(#{1,4})\s+(.*)$', line)
        if h:
            para(buf)
            buf = []
            level = len(h.group(1))
            text = h.group(2).strip()
            anchor = slug(text, used)
            body = inline(text, link_fix)
            if level > 1:
                toc.append((level, re.sub(r'<[^>]+>', '', body), anchor))
            out.append(f'<h{level} id="{anchor}"><a class="anchor" href="#{anchor}" aria-hidden="true">#</a>{body}</h{level}>')
            i += 1
            continue
        if re.match(r'^\s*([-*]|\d+\.)\s+', line) and not buf:
            html_list, i = list_block(i)
            out.append(html_list)
            continue
        if line.startswith('|') and i + 1 < len(lines) and re.match(r'^\|[\s:|-]+\|\s*$', lines[i + 1]):
            para(buf)
            buf = []
            rows = []
            j = i
            while j < len(lines) and lines[j].startswith('|'):
                if j != i + 1:
                    cells = re.split(r'(?<!\\)\|', lines[j].strip()[1:-1])
                    rows.append([c.strip().replace('\\|', '|') for c in cells])
                j += 1
            aligns = ['right' if c.strip().endswith(':') and not c.strip().startswith(':') else ''
                      for c in lines[i + 1].strip()[1:-1].split('|')]
            head = ''.join(f"<th>{inline(c, link_fix)}</th>" for c in rows[0])
            body = ''.join('<tr>' + ''.join(
                f'<td{" class=r" if k < len(aligns) and aligns[k] else ""}>{inline(c, link_fix)}</td>'
                for k, c in enumerate(r)) + '</tr>' for r in rows[1:])
            out.append(f'<div class="table"><table><thead><tr>{head}</tr></thead><tbody>{body}</tbody></table></div>')
            i = j
            continue
        if line.startswith('>'):
            para(buf)
            buf = []
            quote = []
            while i < len(lines) and lines[i].startswith('>'):
                quote.append(lines[i][1:].lstrip() if len(lines[i]) > 1 else '')
                i += 1
            inner, _ = render('\n'.join(quote), link_fix)
            out.append(f"<blockquote>{inner}</blockquote>")
            continue
        if re.match(r'^(---+|\*\*\*+)\s*$', line):
            para(buf)
            buf = []
            out.append('<hr>')
            i += 1
            continue
        if not line.strip():
            para(buf)
            buf = []
            i += 1
            continue
        buf.append(line)
        i += 1
    para(buf)
    return '\n'.join(out), toc


# ============================================================== site

def read_nav():
    """docs/_nav.md -> [(section or None, title, path)]"""
    items, section = [], None
    for line in open(os.path.join(DOCS, '_nav.md')):
        if line.startswith('## '):
            section = line[3:].strip()
        m = re.match(r'^- \[(.+)\]\((.+\.md)\)', line.strip())
        if m:
            items.append((section, m.group(1), m.group(2)))
    return items


def out_path(md_path):
    return md_path[:-3] + '.html'


def rel(from_md, to):
    return os.path.relpath(to, os.path.dirname(from_md) or '.').replace(os.sep, '/')


def make_link_fix(page, pages, problems, files):
    """Rewrites a link in `page`: .md pages become .html; other repo files (examples, std/*.tn)
    are copied into the site under src/ so it works on its own. Records links to check."""
    def fix(url):
        if re.match(r'^[a-z]+:', url):
            return url
        if url.startswith('#'):
            problems.append((page, url[1:], page))
            return url
        path, _, frag = url.partition('#')
        target = os.path.normpath(os.path.join(os.path.dirname(page), path)).replace(os.sep, '/')
        if target.endswith('.md') and target in pages:
            if frag:
                problems.append((page, frag, target))
            return rel(page, out_path(target)) + ('#' + frag if frag else '')
        repo_file = os.path.normpath(os.path.join(DOCS, target))
        if target.endswith('.md') and repo_file.startswith(DOCS + os.sep):
            problems.append((page, None, target))
            return url
        if not os.path.exists(repo_file):
            problems.append((page, None, os.path.relpath(repo_file, ROOT)))
            return url
        src = 'src/' + os.path.relpath(repo_file, ROOT).replace(os.sep, '/')
        if os.path.isdir(repo_file):
            files.update(os.path.join(dp, f) for dp, _, fs in os.walk(repo_file) for f in fs
                         if not f.startswith('.') and '/build' not in dp)
            src += '/'
        else:
            files.add(repo_file)
        return rel(page, src) + ('#' + frag if frag else '')
    return fix


def page_html(page, title, body, toc, nav, prev_next, depth):
    up = '../' * depth
    side, section = [], 0
    for sec, t, p in nav:
        if sec != section:
            if side:
                side.append('</ul>')
            section = sec
            side.append(f'<div class="sec">{html.escape(sec)}</div><ul>' if sec else '<ul>')
        cur = ' class="cur" aria-current="page"' if p == page else ''
        side.append(f'<li><a href="{up}{out_path(p)}"{cur}>{html.escape(t)}</a></li>')
    side.append('</ul>')
    toc_items = ''.join(f'<li class="l{lvl}"><a href="#{a}">{t}</a></li>' for lvl, t, a in toc if lvl <= 3)
    toc_html = f'<nav class="toc" aria-label="On this page"><div class="sec">On this page</div><ul>{toc_items}</ul></nav>' \
        if len(toc) > 2 else ''
    pn = []
    if prev_next[0]:
        pn.append(f'<a class="prev" href="{up}{out_path(prev_next[0][1])}"><span>Previous</span>{html.escape(prev_next[0][0])}</a>')
    if prev_next[1]:
        pn.append(f'<a class="next" href="{up}{out_path(prev_next[1][1])}"><span>Next</span>{html.escape(prev_next[1][0])}</a>')
    source = f'docs/{page}'
    return f'''<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{html.escape(title)}{'' if title == 'Tern' else ' · Tern'}</title>
<link rel="stylesheet" href="{up}style.css">
<link rel="icon" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 16 16'%3E%3Cpath d='M8 1 15 8 8 15 1 8z' fill='%23e0533a'/%3E%3C/svg%3E">
<script>try{{var t=localStorage.getItem('tern-theme');if(t)document.documentElement.dataset.theme=t}}catch(e){{}}</script>
</head>
<body>
<header class="top">
  <button class="menu" aria-label="Menu">&#9776;</button>
  <a class="brand" href="{up}index.html">Tern</a>
  <div class="search"><input type="search" placeholder="Search the docs  ( / )" aria-label="Search"><div class="results" hidden></div></div>
  <button class="theme" aria-label="Toggle dark mode">&#9680;</button>
</header>
<div class="layout">
<nav class="side" aria-label="Documentation">{''.join(side)}</nav>
<main>
<article{' class="home"' if page == 'index.md' else ''}>
{body}
</article>
<div class="pn">{''.join(pn)}</div>
<footer>Source: <code>{html.escape(source)}</code>. Every example on this page is compiled and run by <code>tests/docs.py</code>.</footer>
</main>
{toc_html}
</div>
<script>window.TERN_ROOT="{up}";</script>
<script src="{up}search.js"></script>
<script src="{up}site.js"></script>
</body>
</html>
'''


def search_entries(page, title, md):
    """One entry per section: (page title, heading, anchor, plain text)."""
    entries, used = [], set()
    heading, anchor, buf = title, '', []

    def flush():
        text = re.sub(r'\s+', ' ', re.sub(r'[`*|#>\[\]]', ' ', ' '.join(buf))).strip()
        entries.append({'p': title, 'h': heading, 'u': out_path(page) + ('#' + anchor if anchor else ''),
                        't': text[:600]})

    in_code = False
    for line in md.split('\n'):
        if line.strip().startswith('```'):
            in_code = not in_code
            continue
        m = re.match(r'^(#{1,4})\s+(.*)$', line)
        if m and not in_code:
            if buf or heading != title:
                flush()
            heading = re.sub(r'`', '', m.group(2).strip())
            anchor = slug(m.group(2).strip(), used)
            buf = []
            continue
        if not in_code:
            buf.append(line)
    flush()
    return entries


def build(out_dir, check=False):
    nav = read_nav()
    pages = {p for _, _, p in nav}
    missing = [p for p in pages if not os.path.exists(os.path.join(DOCS, p))]
    problems, anchors, index, files = [], {}, [], set()
    rendered = {}
    for n, (sec, title, page) in enumerate(nav):
        if page in missing:
            continue
        md = open(os.path.join(DOCS, page)).read()
        body, toc = render(md, make_link_fix(page, pages, problems, files))
        anchors[page] = set(re.findall(r' id="([^"]+)"', body))
        m = re.match(r'#\s+(.*)', md)
        full_title = re.sub(r'`', '', m.group(1)) if m else title
        live = [x for x in nav if x[2] not in missing]
        k = live.index((sec, title, page))
        prev_next = ((live[k - 1][1], live[k - 1][2]) if k > 0 else None,
                     (live[k + 1][1], live[k + 1][2]) if k + 1 < len(live) else None)
        rendered[page] = (full_title, body, toc, prev_next)
        index += search_entries(page, full_title, md)
    bad = []
    for page, frag, target in problems:
        if frag is None:
            bad.append(f"{page}: broken link to {target} (missing, or a page not in docs/_nav.md)")
        elif target in anchors and frag not in anchors[target]:
            bad.append(f"{page}: link to {target}#{frag}: no such heading")
    if missing:
        bad += [f"docs/_nav.md lists {p}, which doesn't exist" for p in sorted(missing)]
    if check:
        for b in bad:
            print(b)
        print(f"{len(rendered)} pages, {len(bad)} problem(s)")
        return 1 if bad else 0
    if os.path.exists(out_dir):
        shutil.rmtree(out_dir)
    live_nav = [x for x in nav if x[2] not in missing]
    for page, (title, body, toc, pn) in rendered.items():
        dest = os.path.join(out_dir, out_path(page))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        with open(dest, 'w') as fh:
            fh.write(page_html(page, title, body, toc, live_nav, pn, page.count('/')))
    for f in files:
        dest = os.path.join(out_dir, 'src', os.path.relpath(f, ROOT))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        shutil.copy(f, dest)
    assets = os.path.join(DOCS, '_site')
    for name in os.listdir(assets):
        shutil.copy(os.path.join(assets, name), os.path.join(out_dir, name))
    with open(os.path.join(out_dir, 'search.js'), 'w') as fh:
        fh.write('window.TERN_SEARCH=' + json.dumps(index, separators=(',', ':')) + ';\n')
    for b in bad:
        print('warning:', b)
    print(f"wrote {len(rendered)} pages to {os.path.relpath(out_dir)}/ (open {os.path.relpath(out_dir)}/index.html)")
    return 0


def main():
    out = os.path.join(ROOT, 'build', 'site')
    if '-o' in sys.argv:
        out = os.path.abspath(sys.argv[sys.argv.index('-o') + 1])
    return build(out, check='--check' in sys.argv)


if __name__ == '__main__':
    sys.exit(main())
