whitespace = ' \t\n\r\x0b\x0c'
ascii_lowercase = 'abcdefghijklmnopqrstuvwxyz'
ascii_uppercase = 'ABCDEFGHIJKLMNOPQRSTUVWXYZ'
ascii_letters = ascii_lowercase + ascii_uppercase
digits = '0123456789'
hexdigits = digits + 'abcdef' + 'ABCDEF'
octdigits = '01234567'
punctuation = '!"#$%&\'()*+,-./:;<=>?@[\\]^_`{|}~'
printable = digits + ascii_letters + punctuation + whitespace

def capwords(s, sep=None):
    return (sep or ' ').join([word.capitalize() for word in s.split(sep)])

class Template:
    delimiter = '$'

    def __init__(self, template):
        self.template = template

    def _render(self, mapping, safe):
        text = self.template
        out = []
        i = 0
        n = len(text)
        while i < n:
            ch = text[i]
            if ch != '$':
                out.append(ch)
                i += 1
                continue
            if i + 1 < n and text[i + 1] == '$':
                out.append('$')
                i += 2
                continue
            braced = i + 1 < n and text[i + 1] == '{'
            j = i + 2 if braced else i + 1
            start = j
            while j < n and (text[j].isalnum() or text[j] == '_'):
                j += 1
            name = text[start:j]
            if braced:
                if j >= n or text[j] != '}' or not name:
                    if safe:
                        out.append(ch)
                        i += 1
                        continue
                    raise ValueError('Invalid placeholder in string')
                j += 1
            if not name:
                if safe:
                    out.append(ch)
                    i += 1
                    continue
                raise ValueError('Invalid placeholder in string')
            if name in mapping:
                out.append(str(mapping[name]))
            elif safe:
                out.append(text[i:j])
            else:
                raise KeyError(name)
            i = j
        return ''.join(out)

    def substitute(self, mapping=None, **kwargs):
        values = dict(mapping) if mapping is not None else {}
        values.update(kwargs)
        return self._render(values, False)

    def safe_substitute(self, mapping=None, **kwargs):
        values = dict(mapping) if mapping is not None else {}
        values.update(kwargs)
        return self._render(values, True)
