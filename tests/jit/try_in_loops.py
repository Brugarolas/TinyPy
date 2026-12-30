"""A try inside a compiled loop (the loop a region): BEGIN_TRY and a try
body's END_TRY are no code, the frame's exception entries are those of the
pc where native code entered it, and every way out (a guard, a side exit,
an error, the poll) gives the frame the entries open where it leaves
(tinyjit_sync_tries); the handler's code is not the region's and runs in the
interpreter. break, continue and return cross a finally or a with; else; nested
tries; inner loops; a loop that raises on many trips; what the handler reads.
Every function runs hot first; the values are CPython's."""
import sys


def tb_of(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name, tb.tb_lineno))
        tb = tb.tb_next
    return out


class Box:
    def __init__(self, v):
        self.v = v


def body(n, k):
    total = 0
    caught = 0
    for i in range(n):
        d = i % k if k else i + 1
        try:
            total += 100000 // d
        except ZeroDivisionError:
            caught += 1
            total -= i
    return total, caught


def body_float(xs):
    s = 0.0
    bad = []
    for i in range(len(xs)):
        try:
            s += 1.0 / xs[i]
        except ZeroDivisionError:
            bad.append(i)
    return s, bad


def handler_reads(xs):
    seen = []
    last = None
    for x in xs:
        last = x * 2
        try:
            y = 100 // x
        except ZeroDivisionError:
            seen.append(last)
    return seen, last


def with_else(xs):
    t = 0
    for x in xs:
        try:
            y = 10 // x
        except ZeroDivisionError:
            t -= 1
        else:
            t += y
    return t


def finally_break(xs):
    t = 0
    for x in xs:
        try:
            if x < 0:
                break
            if x == 0:
                continue
            t += x
        finally:
            t += 1
    return t


def finally_return(xs, stop):
    t = 0
    for x in xs:
        try:
            if x == stop:
                return 'early', t
            t += x
        finally:
            t += 1
    return 'end', t


def finally_exception(xs, log):
    t = 0
    try:
        for x in xs:
            try:
                t += 100 // x
            finally:
                t += 1
    except ZeroDivisionError:
        log.append('outer')
    return t, log


def nested(xs):
    out = 0
    for x in xs:
        try:
            try:
                out += 10 // x
            except ZeroDivisionError:
                out -= 1
                raise KeyError(x)
        except KeyError as e:
            out += 1000 + e.args[0]
    return out


def exception_in_handler(xs):
    try:
        for x in xs:
            try:
                y = 10 // x
            except ZeroDivisionError:
                z = [][0]
    except IndexError as e:
        return 'index', type(e.__context__).__name__
    return 'done'


def reraise_in_loop(xs):
    try:
        for x in xs:
            try:
                y = 10 // x
            except ZeroDivisionError:
                raise
    except ZeroDivisionError as e:
        return 'reraised', tb_of(e)
    return 'done', y


def raise_from_in_loop(xs):
    try:
        for x in xs:
            try:
                y = 10 // x
            except ZeroDivisionError as e:
                raise ValueError('bad') from e
    except ValueError as e:
        return 'from', type(e.__cause__).__name__
    return 'done'


def exc_info_in_loop(xs):
    names = []
    for x in xs:
        try:
            y = 10 // x
        except ZeroDivisionError:
            names.append(sys.exc_info()[0].__name__)
        names.append(sys.exc_info()[0])
    return names[-3:], len(names)


def return_in_try(xs, stop):
    for x in xs:
        try:
            if x == stop:
                return 'found', x
        except ValueError:
            pass
    return 'none'


def clean():
    return sys.exc_info()


def inner_try(rows):
    total = 0
    caught = 0
    for row in rows:
        for v in row:
            try:
                total += 1000 // v
            except ZeroDivisionError:
                caught += 1
    return total, caught


def try_around_inner(rows):
    total = 0
    caught = 0
    for row in rows:
        try:
            for v in row:
                total += 1000 // v
        except ZeroDivisionError:
            caught += 1
    return total, caught


def by_kinds(objs, d, keys):
    out = []
    for i in range(len(objs)):
        try:
            out.append(objs[i].v + d[keys[i]])
        except AttributeError:
            out.append('attr')
        except KeyError:
            out.append('key')
    return out[-4:], len(out)


def by_index(xs, n):
    out = 0
    misses = 0
    for i in range(n):
        try:
            out += xs[i]
        except IndexError:
            misses += 1
    return out, misses


def inv(x):
    return 1.0 / x


def by_inlined(xs):
    s = 0.0
    bad = 0
    tb = None
    for x in xs:
        try:
            s += inv(x)
        except ZeroDivisionError as e:
            bad += 1
            tb = tb_of(e)
    return s, bad, tb


def overflow_in_try(n):
    total = 1
    for i in range(n):
        try:
            total = total * 3 + i
        except ZeroDivisionError:
            total = 0
    return total % 1000003, total.bit_length()


class Counter:
    def __init__(self):
        self.enter = 0
        self.exit = 0
        self.seen = []

    def __enter__(self):
        self.enter += 1
        return self

    def __exit__(self, kind, value, tb):
        self.exit += 1
        if kind is not None:
            self.seen.append(kind.__name__)
        return kind is KeyError


def with_body(n):
    c = Counter()
    total = 0
    for i in range(n):
        with c:
            total += i & 255
    return total, c.enter, c.exit


def with_break_continue(xs):
    c = Counter()
    total = 0
    for x in xs:
        with c:
            if x < 0:
                break
            if x == 0:
                continue
            total += x
    return total, c.enter, c.exit


def with_return(xs, stop):
    c = Counter()
    for x in xs:
        with c:
            if x == stop:
                return 'early', c.enter, c.exit
    return 'end', c.enter, c.exit


def with_suppress(xs):
    c = Counter()
    total = 0
    for x in xs:
        with c:
            if x == 5:
                raise KeyError(x)
            total += 100 // x
    return total, c.enter, c.exit, c.seen


def with_propagate(xs):
    c = Counter()
    total = 0
    try:
        for x in xs:
            with c:
                total += 100 // x
    except ZeroDivisionError:
        return 'caught', total, c.enter, c.exit, c.seen
    return 'done', total, c.enter, c.exit


def objects_in_try(xs):
    b = None
    out = []
    for x in xs:
        try:
            b = Box(x)
            b.v = 100 // x
        except ZeroDivisionError:
            out.append(b.v)
    return out, b.v


# A raise in a handler that an outer handler takes, in a range loop entered
# by its range() call (a virtual iterator): the edge into the raise's hole is
# inside the loop, which the handlers go on with.
def raise_in_handler(n):
    total = 0
    for i in range(n):
        try:
            try:
                if i == 2:
                    raise ValueError('inner')
                total += i
            except ValueError:
                total += 10
                raise KeyError('outer')
        except KeyError:
            total += 100
    return total


# Module level: a loop compiled as a function of its own, whose inner loop
# has a try (side entries come back into its region after its calls).
MODULE_ROWS = []
for leaf in [1, 2, 3]:
    row = []
    for n in range(50):
        try:
            row.append(n * leaf)
        except KeyError:
            pass
    MODULE_ROWS.append(row)


XS = list(range(1, 3000))
XS_ZEROS = [i % 7 for i in range(3000)]
XS_ZERO_MID = list(range(1, 1500)) + [0] + list(range(1, 1500))
XS_FIRST = [0] + list(range(1, 2000))
FL = [float(i % 5) for i in range(3000)]
ROWS = [[1 + (j + k) % 9 for j in range(40)] for k in range(80)]
ROWS_Z = [[(j + k) % 9 for j in range(40)] for k in range(80)]
D = {k: k for k in range(500)}
BOXES = [Box(i) for i in range(1500)]
MIXED = [Box(i) if i % 50 else object() for i in range(1500)]
KEYS = [i % 600 for i in range(1500)]
WITH_XS = [1, 2, 0, 3] * 300 + [-1, 5]

CALLS = [
    'body(3000, 0)', 'body(3000, 0)', 'body(3000, 1000)', 'body(3000, 7)', 'body(3000, 2)', 'body(3000, 1)',
    'body(3000, 0)', 'body(3000, 3)',
    'body_float(FL)', 'body_float(FL)', 'body_float([1.0] * 3000)',
    'handler_reads(XS)', 'handler_reads(XS_ZEROS)', 'handler_reads(XS_ZEROS)', 'handler_reads(XS_FIRST)',
    'with_else(XS)', 'with_else(XS_ZEROS)', 'with_else(XS_ZEROS)',
    'finally_break([1, 2, 0, 3] * 500 + [-1, 9])', 'finally_break([1, 2, 0, 3] * 500 + [-1, 9])',
    'finally_break([0] * 3000)',
    'finally_return(XS, -1)', 'finally_return(XS, -1)', 'finally_return(XS, 2500)', 'finally_return(XS, 1)',
    'finally_exception(XS, [])', 'finally_exception(XS, [])', 'finally_exception(XS_ZERO_MID, [])',
    'nested(XS)', 'nested(XS_ZEROS)', 'nested(XS_ZEROS)',
    'exception_in_handler(XS)', 'exception_in_handler(XS)', 'exception_in_handler(XS_ZERO_MID)', 'clean()',
    'reraise_in_loop(XS)', 'reraise_in_loop(XS)', 'reraise_in_loop(XS_ZERO_MID)', 'clean()',
    'raise_from_in_loop(XS)', 'raise_from_in_loop(XS)', 'raise_from_in_loop(XS_ZERO_MID)', 'clean()',
    'exc_info_in_loop(XS)', 'exc_info_in_loop(XS_ZEROS)', 'clean()',
    'return_in_try(XS, -1)', 'return_in_try(XS, -1)', 'return_in_try(XS, 2000)', 'clean()',
    'inner_try(ROWS)', 'inner_try(ROWS)', 'inner_try(ROWS_Z)', 'inner_try(ROWS_Z)',
    'try_around_inner(ROWS)', 'try_around_inner(ROWS)', 'try_around_inner(ROWS_Z)',
    'by_kinds(BOXES, D, KEYS)', 'by_kinds(BOXES, D, KEYS)', 'by_kinds(MIXED, D, KEYS)',
    'by_index(XS, 3000)', 'by_index(XS, 3000)', 'by_index(XS, 3100)',
    'by_inlined([1.0, 2.0, 4.0] * 1000)', 'by_inlined([1.0, 2.0, 0.0] * 1000)',
    'overflow_in_try(30)', 'overflow_in_try(30)', 'overflow_in_try(300)',
    'with_body(3000)', 'with_body(3000)',
    'with_break_continue(WITH_XS)', 'with_break_continue(WITH_XS)',
    'with_return(XS, -1)', 'with_return(XS, -1)', 'with_return(XS, 2000)',
    'with_suppress(XS)', 'with_suppress(XS)', 'clean()',
    'with_propagate(XS)', 'with_propagate(XS)', 'with_propagate(XS_ZERO_MID)', 'clean()',
    'objects_in_try(XS)', 'objects_in_try(XS_ZEROS)', 'objects_in_try(XS_ZEROS)',
    'len(MODULE_ROWS)', '[sum(r) for r in MODULE_ROWS]',
] + ['raise_in_handler(5)'] * 14 + ['raise_in_handler(3000)', 'raise_in_handler(1)', 'raise_in_handler(5)']


# The value of each call under CPython 3.15.3, in order.
EXPECTED = [
    (856882, 0),
    (856882, 0),
    (2240874, 3),
    (104400263, 429),
    (147751500, 1500),
    (-4498500, 3000),
    (856882, 0),
    (148501500, 1000),
    (1249.9999999999993, [0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 70, 75, 80, 85, 90, 95, 100, 105, 110, 115, 120, 125, 130, 135, 140, 145, 150, 155, 160, 165, 170, 175, 180, 185, 190, 195, 200, 205, 210, 215, 220, 225, 230, 235, 240, 245, 250, 255, 260, 265, 270, 275, 280, 285, 290, 295, 300, 305, 310, 315, 320, 325, 330, 335, 340, 345, 350, 355, 360, 365, 370, 375, 380, 385, 390, 395, 400, 405, 410, 415, 420, 425, 430, 435, 440, 445, 450, 455, 460, 465, 470, 475, 480, 485, 490, 495, 500, 505, 510, 515, 520, 525, 530, 535, 540, 545, 550, 555, 560, 565, 570, 575, 580, 585, 590, 595, 600, 605, 610, 615, 620, 625, 630, 635, 640, 645, 650, 655, 660, 665, 670, 675, 680, 685, 690, 695, 700, 705, 710, 715, 720, 725, 730, 735, 740, 745, 750, 755, 760, 765, 770, 775, 780, 785, 790, 795, 800, 805, 810, 815, 820, 825, 830, 835, 840, 845, 850, 855, 860, 865, 870, 875, 880, 885, 890, 895, 900, 905, 910, 915, 920, 925, 930, 935, 940, 945, 950, 955, 960, 965, 970, 975, 980, 985, 990, 995, 1000, 1005, 1010, 1015, 1020, 1025, 1030, 1035, 1040, 1045, 1050, 1055, 1060, 1065, 1070, 1075, 1080, 1085, 1090, 1095, 1100, 1105, 1110, 1115, 1120, 1125, 1130, 1135, 1140, 1145, 1150, 1155, 1160, 1165, 1170, 1175, 1180, 1185, 1190, 1195, 1200, 1205, 1210, 1215, 1220, 1225, 1230, 1235, 1240, 1245, 1250, 1255, 1260, 1265, 1270, 1275, 1280, 1285, 1290, 1295, 1300, 1305, 1310, 1315, 1320, 1325, 1330, 1335, 1340, 1345, 1350, 1355, 1360, 1365, 1370, 1375, 1380, 1385, 1390, 1395, 1400, 1405, 1410, 1415, 1420, 1425, 1430, 1435, 1440, 1445, 1450, 1455, 1460, 1465, 1470, 1475, 1480, 1485, 1490, 1495, 1500, 1505, 1510, 1515, 1520, 1525, 1530, 1535, 1540, 1545, 1550, 1555, 1560, 1565, 1570, 1575, 1580, 1585, 1590, 1595, 1600, 1605, 1610, 1615, 1620, 1625, 1630, 1635, 1640, 1645, 1650, 1655, 1660, 1665, 1670, 1675, 1680, 1685, 1690, 1695, 1700, 1705, 1710, 1715, 1720, 1725, 1730, 1735, 1740, 1745, 1750, 1755, 1760, 1765, 1770, 1775, 1780, 1785, 1790, 1795, 1800, 1805, 1810, 1815, 1820, 1825, 1830, 1835, 1840, 1845, 1850, 1855, 1860, 1865, 1870, 1875, 1880, 1885, 1890, 1895, 1900, 1905, 1910, 1915, 1920, 1925, 1930, 1935, 1940, 1945, 1950, 1955, 1960, 1965, 1970, 1975, 1980, 1985, 1990, 1995, 2000, 2005, 2010, 2015, 2020, 2025, 2030, 2035, 2040, 2045, 2050, 2055, 2060, 2065, 2070, 2075, 2080, 2085, 2090, 2095, 2100, 2105, 2110, 2115, 2120, 2125, 2130, 2135, 2140, 2145, 2150, 2155, 2160, 2165, 2170, 2175, 2180, 2185, 2190, 2195, 2200, 2205, 2210, 2215, 2220, 2225, 2230, 2235, 2240, 2245, 2250, 2255, 2260, 2265, 2270, 2275, 2280, 2285, 2290, 2295, 2300, 2305, 2310, 2315, 2320, 2325, 2330, 2335, 2340, 2345, 2350, 2355, 2360, 2365, 2370, 2375, 2380, 2385, 2390, 2395, 2400, 2405, 2410, 2415, 2420, 2425, 2430, 2435, 2440, 2445, 2450, 2455, 2460, 2465, 2470, 2475, 2480, 2485, 2490, 2495, 2500, 2505, 2510, 2515, 2520, 2525, 2530, 2535, 2540, 2545, 2550, 2555, 2560, 2565, 2570, 2575, 2580, 2585, 2590, 2595, 2600, 2605, 2610, 2615, 2620, 2625, 2630, 2635, 2640, 2645, 2650, 2655, 2660, 2665, 2670, 2675, 2680, 2685, 2690, 2695, 2700, 2705, 2710, 2715, 2720, 2725, 2730, 2735, 2740, 2745, 2750, 2755, 2760, 2765, 2770, 2775, 2780, 2785, 2790, 2795, 2800, 2805, 2810, 2815, 2820, 2825, 2830, 2835, 2840, 2845, 2850, 2855, 2860, 2865, 2870, 2875, 2880, 2885, 2890, 2895, 2900, 2905, 2910, 2915, 2920, 2925, 2930, 2935, 2940, 2945, 2950, 2955, 2960, 2965, 2970, 2975, 2980, 2985, 2990, 2995]),
    (1249.9999999999993, [0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 70, 75, 80, 85, 90, 95, 100, 105, 110, 115, 120, 125, 130, 135, 140, 145, 150, 155, 160, 165, 170, 175, 180, 185, 190, 195, 200, 205, 210, 215, 220, 225, 230, 235, 240, 245, 250, 255, 260, 265, 270, 275, 280, 285, 290, 295, 300, 305, 310, 315, 320, 325, 330, 335, 340, 345, 350, 355, 360, 365, 370, 375, 380, 385, 390, 395, 400, 405, 410, 415, 420, 425, 430, 435, 440, 445, 450, 455, 460, 465, 470, 475, 480, 485, 490, 495, 500, 505, 510, 515, 520, 525, 530, 535, 540, 545, 550, 555, 560, 565, 570, 575, 580, 585, 590, 595, 600, 605, 610, 615, 620, 625, 630, 635, 640, 645, 650, 655, 660, 665, 670, 675, 680, 685, 690, 695, 700, 705, 710, 715, 720, 725, 730, 735, 740, 745, 750, 755, 760, 765, 770, 775, 780, 785, 790, 795, 800, 805, 810, 815, 820, 825, 830, 835, 840, 845, 850, 855, 860, 865, 870, 875, 880, 885, 890, 895, 900, 905, 910, 915, 920, 925, 930, 935, 940, 945, 950, 955, 960, 965, 970, 975, 980, 985, 990, 995, 1000, 1005, 1010, 1015, 1020, 1025, 1030, 1035, 1040, 1045, 1050, 1055, 1060, 1065, 1070, 1075, 1080, 1085, 1090, 1095, 1100, 1105, 1110, 1115, 1120, 1125, 1130, 1135, 1140, 1145, 1150, 1155, 1160, 1165, 1170, 1175, 1180, 1185, 1190, 1195, 1200, 1205, 1210, 1215, 1220, 1225, 1230, 1235, 1240, 1245, 1250, 1255, 1260, 1265, 1270, 1275, 1280, 1285, 1290, 1295, 1300, 1305, 1310, 1315, 1320, 1325, 1330, 1335, 1340, 1345, 1350, 1355, 1360, 1365, 1370, 1375, 1380, 1385, 1390, 1395, 1400, 1405, 1410, 1415, 1420, 1425, 1430, 1435, 1440, 1445, 1450, 1455, 1460, 1465, 1470, 1475, 1480, 1485, 1490, 1495, 1500, 1505, 1510, 1515, 1520, 1525, 1530, 1535, 1540, 1545, 1550, 1555, 1560, 1565, 1570, 1575, 1580, 1585, 1590, 1595, 1600, 1605, 1610, 1615, 1620, 1625, 1630, 1635, 1640, 1645, 1650, 1655, 1660, 1665, 1670, 1675, 1680, 1685, 1690, 1695, 1700, 1705, 1710, 1715, 1720, 1725, 1730, 1735, 1740, 1745, 1750, 1755, 1760, 1765, 1770, 1775, 1780, 1785, 1790, 1795, 1800, 1805, 1810, 1815, 1820, 1825, 1830, 1835, 1840, 1845, 1850, 1855, 1860, 1865, 1870, 1875, 1880, 1885, 1890, 1895, 1900, 1905, 1910, 1915, 1920, 1925, 1930, 1935, 1940, 1945, 1950, 1955, 1960, 1965, 1970, 1975, 1980, 1985, 1990, 1995, 2000, 2005, 2010, 2015, 2020, 2025, 2030, 2035, 2040, 2045, 2050, 2055, 2060, 2065, 2070, 2075, 2080, 2085, 2090, 2095, 2100, 2105, 2110, 2115, 2120, 2125, 2130, 2135, 2140, 2145, 2150, 2155, 2160, 2165, 2170, 2175, 2180, 2185, 2190, 2195, 2200, 2205, 2210, 2215, 2220, 2225, 2230, 2235, 2240, 2245, 2250, 2255, 2260, 2265, 2270, 2275, 2280, 2285, 2290, 2295, 2300, 2305, 2310, 2315, 2320, 2325, 2330, 2335, 2340, 2345, 2350, 2355, 2360, 2365, 2370, 2375, 2380, 2385, 2390, 2395, 2400, 2405, 2410, 2415, 2420, 2425, 2430, 2435, 2440, 2445, 2450, 2455, 2460, 2465, 2470, 2475, 2480, 2485, 2490, 2495, 2500, 2505, 2510, 2515, 2520, 2525, 2530, 2535, 2540, 2545, 2550, 2555, 2560, 2565, 2570, 2575, 2580, 2585, 2590, 2595, 2600, 2605, 2610, 2615, 2620, 2625, 2630, 2635, 2640, 2645, 2650, 2655, 2660, 2665, 2670, 2675, 2680, 2685, 2690, 2695, 2700, 2705, 2710, 2715, 2720, 2725, 2730, 2735, 2740, 2745, 2750, 2755, 2760, 2765, 2770, 2775, 2780, 2785, 2790, 2795, 2800, 2805, 2810, 2815, 2820, 2825, 2830, 2835, 2840, 2845, 2850, 2855, 2860, 2865, 2870, 2875, 2880, 2885, 2890, 2895, 2900, 2905, 2910, 2915, 2920, 2925, 2930, 2935, 2940, 2945, 2950, 2955, 2960, 2965, 2970, 2975, 2980, 2985, 2990, 2995]),
    (3000.0, []),
    ([], 5998),
    ([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], 6),
    ([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], 6),
    ([0], 3998),
    27,
    9433,
    9433,
    5001,
    5001,
    3000,
    ('end', 4501499),
    ('end', 4501499),
    ('early', 3126249),
    ('early', 0),
    (3481, []),
    (3481, []),
    (1982, ['outer']),
    27,
    438433,
    438433,
    'done',
    'done',
    ('index', 'ZeroDivisionError'),
    (None, None, None),
    ('done', 0),
    ('done', 0),
    ('reraised', [('reraise_in_loop', 143)]),
    (None, None, None),
    'done',
    'done',
    ('from', 'ZeroDivisionError'),
    (None, None, None),
    ([None, None, None], 2999),
    ([None, None, None], 3429),
    (None, None, None),
    'none',
    'none',
    ('found', 2000),
    (None, None, None),
    (1004468, 0),
    (1004468, 0),
    (965271, 355),
    (965271, 355),
    (1004468, 0),
    (1004468, 0),
    (71776, 80),
    ([1792, 1794, 1796, 1798], 1500),
    ([1792, 1794, 1796, 1798], 1500),
    ([1792, 1794, 1796, 1798], 1500),
    (4498500, 1),
    (4498500, 1),
    (4498500, 101),
    (1750.0, 0, None),
    (1500.0, 1000, [('by_inlined', 245), ('inv', 236)]),
    (28867, 48),
    (28867, 48),
    (734057, 476),
    (375876, 3000, 3000),
    (375876, 3000, 3000),
    (1800, 1201, 1201),
    (1800, 1201, 1201),
    ('end', 2999, 2999),
    ('end', 2999, 2999),
    ('early', 2000, 1999),
    (462, 2999, 2999, ['KeyError']),
    (462, 2999, 2999, ['KeyError']),
    (None, None, None),
    ('done', 482, 2999, 2999),
    ('done', 482, 2999, 2999),
    ('caught', 482, 1500, 1500, ['ZeroDivisionError']),
    (None, None, None),
    ([], 0),
    ([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], 33),
    ([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], 33),
    3,
    [1225, 2450, 3675],
    118,
    118,
    118,
    118,
    118,
    118,
    118,
    118,
    118,
    118,
    118,
    118,
    118,
    118,
    4498608,
    0,
    118,
]
assert len(EXPECTED) == len(CALLS)
for call, want in zip(CALLS, EXPECTED):
    got = eval(call)
    assert got == want, (call, got, want)
print('ok')
