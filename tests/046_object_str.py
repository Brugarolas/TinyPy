# object.__str__ exists and defaults to __repr__, so every value answers __str__().
assert True.__str__() == 'True' and False.__str__().lower() == 'false'
assert (5).__str__() == '5' and (1.5).__str__() == '1.5' and None.__str__() == 'None'
assert [1, 2].__str__() == '[1, 2]' and (1,).__str__() == '(1,)' and {'a': 1}.__str__() == "{'a': 1}"
assert (2**70).__str__() == '1180591620717411303424' and 's'.__str__() == 's'

class A:
    def __repr__(self):
        return 'A()'

class B:
    def __str__(self):
        return 'b!'

assert str(A()) == 'A()' and A().__str__() == 'A()'
assert str(B()) == 'b!' and B().__str__() == 'b!' and 'B' in repr(B())
assert f'{A()} {B()}' == 'A() b!'
print('ok')
