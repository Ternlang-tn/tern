# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
from .errors import CompileError

# ============================================================== lexer
#
# Indentation-based, like Python: the lexer turns leading whitespace into
# INDENT/DEDENT tokens and line ends into NEWLINE (ignored inside brackets).

KEYWORDS = {'struct', 'fn', 'if', 'elif', 'else', 'while', 'for', 'in', 'return', 'parallel', 'do',
            'mut', 'take', 'true', 'false', 'and', 'or', 'not', 'break', 'continue', 'pass', 'import', 'from',
            'extern', 'export', 'null', 'enum'}
SYMBOLS = ['->', '==', '!=', '<=', '>=', '..', '+=', '-=', '*=', '/=', '%=', '(', ')', '[', ']', '{', '}',
           ',', ':', '.', '=', '+', '-', '*', '/', '%', '<', '>', '&']


class Tok:
    def __init__(self, kind, val, line):
        self.kind, self.val, self.line = kind, val, line


def lex(src, path=None):
    toks, indents = [], [0]
    i, n, line, depth = 0, len(src), 1, 0
    at_line_start = True

    def add(kind, val=None):
        toks.append(Tok(kind, val, line))

    while i < n:
        if at_line_start and depth == 0:
            j, width = i, 0
            while j < n and src[j] in ' \t':
                width += 4 if src[j] == '\t' else 1
                j += 1
            if j >= n:
                break
            if src[j] == '\n':
                line += 1
                i = j + 1
                continue
            if src[j] == '#':
                while j < n and src[j] != '\n':
                    j += 1
                i = j
                continue
            if width > indents[-1]:
                indents.append(width)
                add('indent')
            else:
                while width < indents[-1]:
                    indents.pop()
                    add('dedent')
                if width != indents[-1]:
                    raise CompileError(line, "this line's indentation doesn't match any enclosing block")
            i = j
            at_line_start = False
            continue
        c = src[i]
        if c == '\n':
            if depth == 0 and toks and toks[-1].kind != 'newline':
                add('newline')
            line += 1
            i += 1
            at_line_start = depth == 0
        elif c in ' \t\r':
            i += 1
        elif c == '#':
            while i < n and src[i] != '\n':
                i += 1
        elif c == '\\' and i + 1 < n and src[i + 1] == '\n':
            i += 2
            line += 1
        elif c.isdigit():
            j = i
            while j < n and (src[j].isdigit() or src[j] == '_'):
                j += 1
            if j + 1 < n and src[j] == '.' and src[j + 1].isdigit():
                j += 1
                while j < n and src[j].isdigit():
                    j += 1
                add('float', float(src[i:j].replace('_', '')))
            else:
                add('int', int(src[i:j].replace('_', '')))
            i = j
        elif (c.isalpha() or c == '_') and not (c == 'f' and src[i + 1:i + 2] == '"'):
            j = i
            while j < n and (src[j].isalnum() or src[j] == '_'):
                j += 1
            w = src[i:j]
            add('kw' if w in KEYWORDS else 'name', w)
            i = j
        elif c == '"' or (c == 'f' and i + 1 < n and src[i + 1] == '"'):
            fmt = c == 'f'
            j = i + 2 if fmt else i + 1
            out = []
            fdepth = 0                        # inside {...} of an f-string, quotes nest
            while j < n and src[j] != '\n' and (src[j] != '"' or fdepth > 0):
                if fmt and src[j] == '{':
                    if fdepth == 0 and src[j + 1:j + 2] == '{':
                        out.append('{{')
                        j += 2
                        continue
                    fdepth += 1
                elif fmt and src[j] == '}' and fdepth > 0:
                    fdepth -= 1
                elif fmt and src[j] == '"' and fdepth > 0:
                    k = src.find('"', j + 1)
                    if k < 0:
                        raise CompileError(line, "unterminated string inside f-string")
                    out.append(src[j:k + 1])
                    j = k + 1
                    continue
                if src[j] == '\\' and j + 1 < n and fdepth == 0:
                    esc = src[j + 1]
                    out.append({'n': '\n', 't': '\t', 'r': '\r', '0': '\0', '"': '"', '\\': '\\'}.get(esc, '\\' + esc))
                    j += 2
                else:
                    out.append(src[j])
                    j += 1
            if j >= n or src[j] != '"':
                raise CompileError(line, "unterminated string")
            add('fstr' if fmt else 'str', ''.join(out))
            i = j + 1
        else:
            for s in SYMBOLS:
                if src.startswith(s, i):
                    if s in '([{':
                        depth += 1
                    elif s in ')]}':
                        depth = max(0, depth - 1)
                    add('sym', s)
                    i += len(s)
                    break
            else:
                raise CompileError(line, f"unexpected character {c!r}", path)
    if toks and toks[-1].kind != 'newline':
        add('newline')
    while len(indents) > 1:
        indents.pop()
        add('dedent')
    add('eof')
    return toks
