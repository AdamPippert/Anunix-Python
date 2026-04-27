# Test list comprehensions

# Basic
squares = [x*x for x in range(6)]
print(squares)          # [0, 1, 4, 9, 16, 25]

# With filter
evens = [x for x in range(10) if x % 2 == 0]
print(evens)            # [0, 2, 4, 6, 8]

# Over a list
words = ['hello', 'world', 'python']
upper = [w.upper() for w in words]
print(upper)            # ['HELLO', 'WORLD', 'PYTHON']

# Transform + filter
big_squares = [x*x for x in range(10) if x > 5]
print(big_squares)      # [36, 49, 64, 81]

# Nested comprehension feeding outer one
flat = [x*y for x in [1, 2, 3] for y in [10, 20]]
print(flat)             # [10, 20, 20, 40, 30, 60]

# Comprehension result used immediately
total = sum([x for x in range(101)])
print(total)            # 5050

# String methods in comprehension
lengths = [len(w) for w in words]
print(lengths)          # [5, 5, 6]
