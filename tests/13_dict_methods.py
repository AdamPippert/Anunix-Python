# Test dict methods

d = {"a": 1, "b": 2, "c": 3}

# get (existing key)
print(d.get("a"))           # 1

# get (missing key, default None)
print(d.get("z"))           # None

# get (missing key, explicit default)
print(d.get("z", 99))       # 99

# keys / values (sorted for stable output)
ks = d.keys()
ks.sort()
print(ks)                   # ['a', 'b', 'c']

vs = d.values()
vs.sort()
print(vs)                   # [1, 2, 3]

# items — verify via individual lookups
items = d.items()
print(len(items))           # 3
for pair in items:
    print(pair[0], pair[1])  # each key-value

# update
d2 = {"c": 30, "d": 4}
d.update(d2)
print(d.get("c"))           # 30
print(d.get("d"))           # 4

# setdefault (existing key unchanged)
v = d.setdefault("a", 999)
print(v)                    # 1
print(d.get("a"))           # 1

# setdefault (new key set)
v = d.setdefault("e", 5)
print(v)                    # 5
print(d.get("e"))           # 5

# pop (existing key)
v = d.pop("b")
print(v)                    # 2
print(d.get("b"))           # None

# pop (missing key with default)
v = d.pop("nope", 0)
print(v)                    # 0
