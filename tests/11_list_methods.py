# Test list methods

# append
nums = []
nums.append(1)
nums.append(2)
nums.append(3)
print(nums)           # [1, 2, 3]

# extend
nums.extend([4, 5])
print(nums)           # [1, 2, 3, 4, 5]

# insert
nums.insert(0, 0)
print(nums)           # [0, 1, 2, 3, 4, 5]

# pop (last)
v = nums.pop()
print(v)              # 5
print(nums)           # [0, 1, 2, 3, 4]

# pop at index
v = nums.pop(0)
print(v)              # 0
print(nums)           # [1, 2, 3, 4]

# remove
nums.remove(3)
print(nums)           # [1, 2, 4]

# index
i = nums.index(2)
print(i)              # 1

# count
nums.append(2)
c = nums.count(2)
print(c)              # 2

# reverse
nums.reverse()
print(nums)           # [2, 4, 2, 1]

# sort
nums.sort()
print(nums)           # [1, 2, 2, 4]

# copy
other = nums.copy()
other.append(99)
print(nums)           # [1, 2, 2, 4]  (unchanged)
print(other)          # [1, 2, 2, 4, 99]

# clear
nums.clear()
print(nums)           # []
print(len(nums))      # 0
