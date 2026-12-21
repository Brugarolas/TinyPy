# Building strings: join, concatenation, f-strings, format, %, repeat.
words = ['alpha', 'beta', 'gamma', 'delta', 'epsilon', 'zeta', 'eta', 'theta'] * 8
total = 0
for i in range(3000):
    joined = ', '.join(words)
    total += len(joined)
    acc = ''
    for w in words[:16]:
        acc += w
    total += len(acc)
    f = f'{i}: {words[i % 8]} = {i * 1.5} ({total})'
    total += len(f)
    total += len('%d-%s-%f' % (i, words[i % 8], i / 7))
    total += len('{} {} {}'.format(i, words[i % 8], total))
    total += len(words[i % 8] * 7)
    total += len(str(i) + str(total))
print(total)
