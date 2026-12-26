"""More loop-carried values than machine registers: values spilled to the stack, their phis among them (copies between
two spilled values that share a slot are dropped by the allocator)."""


def many_ints(n, m):
    a = b = c = d = e = f = g = h = 0
    p = q = r = s = t = u = v = w = 1
    i1 = i2 = i3 = i4 = i5 = i6 = i7 = i8 = 2
    for i in range(n):
        for j in range(m):
            a += i; b += j; c += a & 7; d += b & 3; e += c ^ j; f += d + 1; g += e & 15; h += f & 1
            p += h & 3; q += p & 1; r += q + i; s += r & 7; t += s ^ i; u += t & 3; v += u + j; w += v & 1
        i1 += w & 1; i2 += i1 & 3; i3 += i2 ^ i; i4 += i3 & 7; i5 += i4 + 1; i6 += i5 & 1; i7 += i6 + i; i8 += i7 & 3
        if i % 3 == 0:
            a, b = b, a
            p, q, r = r, p, q
    return (a, b, c, d, e, f, g, h, p, q, r, s, t, u, v, w, i1, i2, i3, i4, i5, i6, i7, i8)


def many_floats(n, m):
    x0 = x1 = x2 = x3 = x4 = x5 = x6 = x7 = 0.5
    y0 = y1 = y2 = y3 = y4 = y5 = y6 = y7 = 1.5
    z0 = z1 = z2 = z3 = z4 = z5 = z6 = z7 = 2.5
    for i in range(n):
        k = i * 0.001
        for j in range(m):
            x0 += k; x1 += x0 * 0.5; x2 -= x1 * 0.25; x3 += x2 * 0.125; x4 -= k; x5 += x4 * 0.5; x6 += j; x7 -= x6 * 0.001
            y0 += x7 * 0.01; y1 -= y0 * 0.5; y2 += y1 * 0.25; y3 -= y2 * 0.125; y4 += k; y5 -= y4 * 0.5; y6 += y5 * 0.01; y7 += 1.0
        z0 += y7 * 0.001; z1 -= z0 * 0.5; z2 += z1 * 0.25; z3 -= z2 * 0.125; z4 += k; z5 -= z4; z6 += z5 * 0.001; z7 += 1.0
        if i % 4 == 1:
            x0, x1 = x1, x0
            y0, y1, y2 = y2, y0, y1
            z6, z7 = z7, z6
    return [round(v, 6) for v in (x0, x1, x2, x3, x4, x5, x6, x7, y0, y1, y2, y3, y4, y5, y6, y7, z0, z1, z2, z3, z4, z5, z6, z7)]


def lists_and_counters(rows, n):
    # pointers, lengths and indices of several lists live at once, with carried counters
    a = [i * 1.0 for i in range(n)]
    b = [i * 2.0 for i in range(n)]
    c = [i * 0.5 for i in range(n)]
    d = [0.0] * n
    e = [1.0] * n
    f = [0] * n
    s1 = s2 = s3 = s4 = 0.0
    k1 = k2 = k3 = k4 = 0
    for r in range(rows):
        for i in range(n):
            for j in range(i + 1, n):
                d[i] += a[j] * 0.001 - b[i] * 0.0005
                e[j] -= c[i] * 0.0001
                f[i] += j & 1
                k1 += 1; k2 += i; k3 += j; k4 ^= i + j
            s1 += d[i]; s2 += e[i]; s3 += a[i] * c[i]; s4 += f[i]
    return round(s1, 6), round(s2, 6), round(s3, 6), s4, k1, k2, k3, k4, round(d[3], 6), round(e[n - 1], 6), f[0]


def big_rounds():
    # round(x, n) of a value too large to have digits there is the value
    return (round(2.0919596415562128e+114, 6), round(1e16 + 2.0, 2), round(-3.7e22, 3), round(123456789012345.678, 2),
            round(1e300, 5), round(-1e19, 0), round(float('inf'), 3), round(1.25e-5, 400), round(12.3456, 2))


EXPECTED = {
    'many_ints': '(961653, 974947, 33588, 13836, 154563675, 63671751, 67934, 4632, 114083492161995042742932442725915634527047439318305436388366022622905381303918749496921453244849921923716146190643186015692895, 7547413524178695905194799228084254675992573561141928085426595990804257209476263749689105803710687277058551015613151161097957, 1651803709726624701901002539059353081480355260927304940138252487673189930634019344259939602757049697779018837428649826372614, 31551, 144881166, 13673, 62899941, 4541, 219, 611, 128151, 1361, 280897, 200, 119757, 607)',
    'many_floats': '[2.0919596415562128e+114, 3.562478899798567e+115, -1.7471705200215013e+116, -3.7269534616671136e+116, -761.95, -645917.475, 40800.5, -103940.05, -3.745956732852888e+184, 6.36940409212186e+185, 2.78279688629468e+186, -4.0541812173822596e+186, 763.95, -651016.475, -8339458.288125, 5101.5, 770.5, -39039.7125, -746390.646875, 5742298.60168, 47.35, -5247.45, -73.485759, -73.385466]',
    'lists_and_counters': '(373.1, 545.076, 16380.0, 40180.0, 3640, 14560, 32760, 0, 2.2, 0.844, 280)',
    'big_rounds': '(2.0919596415562128e+114, 1.0000000000000002e+16, -3.7e+22, 123456789012345.67, 1e+300, -1e+19, inf, 1.25e-05, 12.35)',
}
RESULTS = {
    'many_ints': many_ints(400, 23),
    'many_floats': many_floats(300, 17),
    'lists_and_counters': lists_and_counters(40, 14),
    'big_rounds': big_rounds(),
}
for name in RESULTS:
    got = str(RESULTS[name])
    assert got == EXPECTED[name], (name, got, EXPECTED[name])
