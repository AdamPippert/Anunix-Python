# Test f-strings

name = "world"
print(f"hello {name}")          # hello world

x = 42
print(f"x = {x}")               # x = 42

a = 3
b = 4
print(f"{a} + {b} = {a + b}")  # 3 + 4 = 7

# f-string with expression
print(f"{'hello'.upper()}")     # HELLO

# Nested value
items = [1, 2, 3]
print(f"len={len(items)}")      # len=3

# Adjacent f-string and string
print(f"pi = " + f"{3.14159}")  # pi = 3.14159

# Escaped braces
print(f"{{not interpolated}}")  # {not interpolated}

# Method call in f-string
class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y
    def __str__(self):
        return f"Point({self.x}, {self.y})"

p = Point(1, 2)
print(f"point is {p}")          # point is Point(1, 2)
