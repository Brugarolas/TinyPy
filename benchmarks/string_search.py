# Searching and transforming: in, find, count, replace, split, startswith, strip.
text = ('The quick brown fox jumps over the lazy dog. ' * 40).strip()
lines = [f'key_{i} = value number {i}; tail' for i in range(200)]
hits = 0
for i in range(600):
    if 'lazy dog' in text: hits += 1
    hits += text.find('fox', i % 50)
    hits += text.count('the')
    hits += len(text.replace('quick', 'slow'))
    hits += len(text.split(' '))
    hits += len(text.split('. '))
    for line in lines:
        if line.startswith('key_1'): hits += 1
        if line.endswith('tail'): hits += 1
        k, v = line.split(' = ')
        hits += len(k.strip()) + len(v.rstrip('tail'))
    hits += len(text.upper()) + len(text.lower())
print(hits)
