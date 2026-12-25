def dedent(text):
    lines = text.split('\n')
    margin = None
    for line in lines:
        stripped = line.lstrip(' \t')
        if not stripped:
            continue
        indent = line[:len(line) - len(stripped)]
        if margin is None:
            margin = indent
        else:
            n = 0
            while n < len(margin) and n < len(indent) and margin[n] == indent[n]:
                n += 1
            margin = margin[:n]
    margin = margin or ''
    result = []
    for line in lines:
        if not line.strip(' \t'):
            result.append('')
        else:
            result.append(line[len(margin):])
    return '\n'.join(result)

def indent(text, prefix, predicate=None):
    result = []
    for line in text.splitlines(True):
        if (predicate(line) if predicate is not None else line.strip()):
            result.append(prefix + line)
        else:
            result.append(line)
    return ''.join(result)

def wrap(text, width=70, initial_indent='', subsequent_indent='', break_long_words=True):
    words = text.split()
    lines = []
    current = initial_indent
    empty = True
    for word in words:
        while True:
            prefix = current if not empty else current
            candidate = current + ('' if empty else ' ') + word
            if len(candidate) <= width:
                current = candidate
                empty = False
                break
            if not empty:
                lines.append(current)
                current = subsequent_indent
                empty = True
                continue
            room = width - len(current)
            if break_long_words and room > 0 and len(word) > room:
                lines.append(current + word[:room])
                word = word[room:]
                current = subsequent_indent
                continue
            current = current + word
            empty = False
            break
    if not empty:
        lines.append(current)
    return lines

def fill(text, width=70, initial_indent='', subsequent_indent=''):
    return '\n'.join(wrap(text, width, initial_indent, subsequent_indent))

def shorten(text, width, placeholder=' [...]'):
    words = text.split()
    joined = ' '.join(words)
    if len(joined) <= width:
        return joined
    result = ''
    for word in words:
        candidate = word if not result else result + ' ' + word
        if len(candidate) + len(placeholder) > width:
            break
        result = candidate
    return (result + placeholder).strip()
