# Random access: len, s[i], slices and iteration over ASCII and non-ASCII text.
ascii_text = 'abcdefghijklmnopqrstuvwxyz0123456789' * 20
uni_text = 'héllo wörld ñandú 日本語テキスト ' * 24
total = 0
for r in range(40):
    n = len(ascii_text)
    for i in range(n):
        if ascii_text[i] == 'q': total += 1
    for i in range(0, n - 8, 7):
        total += len(ascii_text[i:i + 8])
    total += len(ascii_text[::3]) + len(ascii_text[::-1])
    m = len(uni_text)
    for i in range(0, m, 3):
        if uni_text[i] == '語': total += 1
    for i in range(0, m - 6, 11):
        total += len(uni_text[i:i + 6])
    total += len(uni_text[-10:]) + len(uni_text[::-1])
    for ch in ascii_text:
        if ch == 'z': total += 1
    for ch in uni_text:
        if ch == 'ñ': total += 1
print(total)
