# Benchmark: dict insertion and lookup
d = {}
i = 0
while i < 100000:
    d[i] = i * i
    i = i + 1
total = 0
i = 0
while i < 100000:
    total = total + d[i]
    i = i + 1
print(total)
