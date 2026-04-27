# Test string methods

s = "  Hello, World!  "

# strip / lstrip / rstrip
print(s.strip())           # Hello, World!
print(s.lstrip())          # Hello, World!
print(s.rstrip())          #   Hello, World!

# upper / lower
print("hello".upper())     # HELLO
print("WORLD".lower())     # world

# find
print("hello world".find("world"))   # 6
print("hello world".find("xyz"))     # -1

# startswith / endswith
print("hello".startswith("hel"))     # True
print("hello".startswith("xyz"))     # False
print("hello".endswith("llo"))       # True
print("hello".endswith("xyz"))       # False

# replace
print("aabbcc".replace("bb", "XX")) # aaXXcc

# split (whitespace)
words = "the quick brown fox".split()
print(words)               # ['the', 'quick', 'brown', 'fox']
print(len(words))          # 4

# split (separator)
parts = "a,b,c".split(",")
print(parts)               # ['a', 'b', 'c']

# join
print(", ".join(["one", "two", "three"]))  # one, two, three
print("-".join(parts))     # a-b-c
