assert eval("1+2") == 3

code = compile("1+2", "<eval>", "eval")
# print(code)
assert eval(code) == 3

# The compiled constants and nested functions must outlive frontend scratch storage.
text = "a" * 20000
code = compile("lambda x: (x + 1, '" + text + "', f'[{x}]')", "<arena>", "eval")
fn = eval(code)
for i in range(40):
    assert eval(compile("'temporary' + str(123)", "<arena>", "eval")) == "temporary123"
assert fn(7) == (8, text, "[7]")

# Failed lexing and parsing must discard their scratch storage without affecting
# subsequent compilations or the surviving compiled function.
for bad in ("'unterminated", "lambda x:"):
    try:
        compile(bad, "<arena-error>", "eval")
        assert False
    except SyntaxError:
        pass
assert fn(9) == (10, text, "[9]")

# Content equality must deduplicate distinct token buffers, including embedded
# NULs, after the constant map has grown beyond its inline storage.
import gc
strings = ["constant-with-nul-\x00-" + str(i) for i in range(256)]
literals = [repr(s) for s in strings]
source = "lambda: (" + ",".join(literals + literals) + ")"
compiled = eval(compile(source, "<constant-map>", "eval"))
del source
gc.collect()
values = compiled()
for i in range(256):
    assert values[i] == strings[i]
    assert values[i] is values[256 + i]

# Grow maps in several live contexts, then exercise their error cleanup.
nested = ""
for depth in range(10):
    indent = "    " * depth
    nested += indent + "def nested_" + str(depth) + "():\n"
    nested += indent + "    values = (" + ",".join(literals) + ")\n"
bad_nested = nested + "    " * 10 + "return 1 +\n"
for _ in range(10):
    try:
        compile(bad_nested, "<constant-map-error>", "exec")
        assert False
    except SyntaxError:
        pass
nested += "    " * 10 + "return values\n"
for depth in range(8, -1, -1):
    nested += "    " * (depth + 1) + "return nested_" + str(depth + 1) + "()\n"
scope = {}
exec(compile(nested, "<constant-map-nested>", "exec"), scope)
gc.collect()
assert scope["nested_0"]() == tuple(strings)
