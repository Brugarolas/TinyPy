async def main():
    n = 2000
    ch = generate()
    for i in range(0, n):
        prime = await ch.__anext__()
        print(prime)
        ch = filter(ch, prime)


async def generate():
    i = 2
    while true:
        yield i
        i += 1


async def filter(ch, prime):
    async for i in ch:
        if i % prime != 0:
            yield i

main()
