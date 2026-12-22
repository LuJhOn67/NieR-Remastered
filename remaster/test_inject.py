"""Texture keys that two different textures share: python remaster/test_inject.py"""
from inject import SAMPLE, note_key, texture_key

size = 512 * 512 // 2                    # DXT1
one = bytes(size)
two = bytearray(one)
two[SAMPLE + 1] = 1                      # between the sampled parts
key = texture_key(one, 512, 512)
assert key == texture_key(bytes(two), 512, 512) and key != texture_key(one, 1024, 256)

owners, shared = {}, set()
note_key(owners, shared, key, one)
note_key(owners, shared, key, one)       # the same texture in two containers
assert not shared
note_key(owners, shared, key, bytes(two))
assert shared == {key}
print("test_inject: all checks passed")
