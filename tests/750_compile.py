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
