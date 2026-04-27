x = 5
if x > 3:
    print("big")

if x < 3:
    print("small")
else:
    print("not small")

def sign(n):
    if n > 0:
        return 1
    elif n < 0:
        return -1
    else:
        return 0

print(sign(10))
print(sign(-5))
print(sign(0))
