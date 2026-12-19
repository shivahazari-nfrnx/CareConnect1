# Independent SipHash-2-4 (written from the paper), to cross-check the firmware implementation.
M = (1 << 64) - 1
def rotl(x, b): return ((x << b) | (x >> (64 - b))) & M
def sipround(v):
    v0, v1, v2, v3 = v
    v0 = (v0 + v1) & M; v1 = rotl(v1, 13) ^ v0; v0 = rotl(v0, 32)
    v2 = (v2 + v3) & M; v3 = rotl(v3, 16) ^ v2
    v0 = (v0 + v3) & M; v3 = rotl(v3, 21) ^ v0
    v2 = (v2 + v1) & M; v1 = rotl(v1, 17) ^ v2; v2 = rotl(v2, 32)
    return [v0, v1, v2, v3]
def siphash(key, data):
    k0 = int.from_bytes(key[:8], 'little'); k1 = int.from_bytes(key[8:], 'little')
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]
    n = len(data); end = n - n % 8
    for i in range(0, end, 8):
        m = int.from_bytes(data[i:i+8], 'little'); v[3] ^= m; v = sipround(sipround(v)); v[0] ^= m
    b = (n & 0xff) << 56 | int.from_bytes(data[end:], 'little')
    v[3] ^= b; v = sipround(sipround(v)); v[0] ^= b; v[2] ^= 0xff
    for _ in range(4): v = sipround(v)
    return v[0] ^ v[1] ^ v[2] ^ v[3]
key = bytes(range(16)); msg = bytes(range(64))
ok = 0
for line in open('c_vectors.txt'):
    n, h = line.split(); ok += int(h, 16) == siphash(key, msg[:int(n)])
print(f"S1 SipHash cross-check: {ok} of 64 message lengths match an independent implementation")
