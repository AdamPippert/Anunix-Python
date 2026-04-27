# Dict comprehension
squares = {x: x*x for x in range(6)}
print(squares[0], squares[3], squares[5])   # 0 9 25

# Set comprehension
evens = {x for x in range(10) if x % 2 == 0}
print(sorted(list(evens)))                  # would need sorted...

# Check membership
print(2 in evens)   # True
print(3 in evens)   # False
print(len(evens))   # 5 (0,2,4,6,8)

# Dict comp with filter
big = {x: x*x for x in range(10) if x > 5}
print(big[6], big[9])   # 36 81

# Nested dict comp
matrix = {(i, j): i*j for i in range(3) for j in range(3)}
print(matrix[(2, 2)])   # 4
print(matrix[(1, 2)])   # 2
