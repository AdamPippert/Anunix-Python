# Benchmark: string building and method calls
words = ['hello', 'world', 'python', 'benchmark', 'test']
result = []
i = 0
while i < 10000:
    for w in words:
        result.append(w.upper())
    i = i + 1
print(len(result))
print(result[0])
