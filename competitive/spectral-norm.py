# The Computer Language Benchmarks Game
# https://salsa.debian.org/benchmarksgame-team/benchmarksgame/
# Line by line port of Mike Pall's Lua version (single thread)

import sys
from math import sqrt


def A(i, j):
    ij = i + j - 1
    return 1.0 / (ij * (ij - 1) * 0.5 + i)


def Av(x, y, N):
    for i in range(1, N + 1):
        a = 0.0
        for j in range(1, N + 1):
            a = a + x[j] * A(i, j)
        y[i] = a


def Atv(x, y, N):
    for i in range(1, N + 1):
        a = 0.0
        for j in range(1, N + 1):
            a = a + x[j] * A(j, i)
        y[i] = a


def AtAv(x, y, t, N):
    Av(x, t, N)
    Atv(t, y, N)


def main(N):
    u = [1.0] * (N + 1)
    v = [0.0] * (N + 1)
    t = [0.0] * (N + 1)

    for _ in range(10):
        AtAv(u, v, t, N)
        AtAv(v, u, t, N)

    vBv = 0.0
    vv = 0.0
    for i in range(1, N + 1):
        ui = u[i]
        vi = v[i]
        vBv = vBv + ui * vi
        vv = vv + vi * vi
    print(f'{sqrt(vBv / vv):.9f}')


main(int(sys.argv[1]) if len(sys.argv) > 1 else 1000)
