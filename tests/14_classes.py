# Test user-defined classes

# Basic class with __init__ and methods
class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y
    def distance_from_origin(self):
        return (self.x * self.x + self.y * self.y) ** 0.5
    def __repr__(self):
        pass  # not yet hooked up — just test attr access

p = Point(3.0, 4.0)
print(p.x)                       # 3.0
print(p.y)                       # 4.0
print(p.distance_from_origin())  # 5.0

# Mutable state
class Counter:
    def __init__(self, start):
        self.n = start
    def inc(self):
        self.n = self.n + 1
    def get(self):
        return self.n

c = Counter(0)
c.inc()
c.inc()
c.inc()
print(c.get())   # 3

# Class variable
class Config:
    debug = False
    version = 42

print(Config.debug)    # False
print(Config.version)  # 42

# Single inheritance
class Shape:
    def __init__(self, color):
        self.color = color
    def describe(self):
        print('A ' + self.color + ' shape')

class Rectangle(Shape):
    def __init__(self, color, w, h):
        self.color = color
        self.w = w
        self.h = h
    def area(self):
        return self.w * self.h

r = Rectangle('red', 4, 5)
r.describe()        # A red shape
print(r.area())     # 20
print(r.color)      # red

# Multiple instances are independent
a = Counter(10)
b = Counter(20)
a.inc()
print(a.get())  # 11
print(b.get())  # 20
