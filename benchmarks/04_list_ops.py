# Benchmark: list building and sorting
data = []
i = 0
while i < 50000:
    data.append(50000 - i)
    i = i + 1
data.sort()
print(data[0], data[24999], data[49999])
