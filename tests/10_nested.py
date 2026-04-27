def outer(x):
    def inner(y):
        return x + y
    return inner(10)

def apply_twice(f, x):
    return f(f(x))

def inc(n):
    return n + 1

print(outer(5))
print(outer(-3))
print(apply_twice(inc, 0))
print(apply_twice(inc, 10))
