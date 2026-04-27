def fact(n):
    if n <= 1:
        return 1
    return n * fact(n - 1)

def fib(n):
    if n <= 1:
        return n
    return fib(n - 1) + fib(n - 2)

print(fact(0))
print(fact(1))
print(fact(5))
print(fact(10))
print(fib(0))
print(fib(1))
print(fib(7))
print(fib(10))
