# Test **kwargs

def greet(name, greeting="Hello"):
    print(f"{greeting}, {name}!")

greet("Alice")                  # Hello, Alice!
greet("Bob", greeting="Hi")    # Hi, Bob!
greet(name="Carol", greeting="Hey")  # Hey, Carol!

# **kwargs collector
def info(**kwargs):
    for k in sorted(kwargs.keys()):
        print(f"{k}={kwargs[k]}")

info(a=1, b=2, c=3)            # a=1 b=2 c=3

# Mixed *args and **kwargs
def mixed(*args, **kwargs):
    print(args)
    for k in sorted(kwargs.keys()):
        print(f"{k}={kwargs[k]}")

mixed(1, 2, 3, x=10, y=20)    # (1, 2, 3) x=10 y=20

# Default + kwargs
def make_point(x=0, y=0, **extra):
    print(f"({x},{y})")
    for k in sorted(extra.keys()):
        print(f"  {k}={extra[k]}")

make_point(x=3, y=4, z=5)     # (3,4) z=5
