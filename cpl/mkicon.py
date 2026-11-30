"""mkicon.py: fat32cpl.ico, 32x32 16 colours: a hard disk drive with "32" on its front."""
import struct, os
PAL = [(0, 0, 0), (128, 0, 0), (0, 128, 0), (128, 128, 0), (0, 0, 128), (128, 0, 128), (0, 128, 128), (192, 192, 192),
       (128, 128, 128), (255, 0, 0), (0, 255, 0), (255, 255, 0), (0, 0, 255), (255, 0, 255), (0, 255, 255), (255, 255, 255)]
BLACK, GREEN, NAVY, SILVER, GREY, LIME, WHITE = 0, 2, 4, 7, 8, 10, 15
W = H = 32
px = [[None] * W for _ in range(H)]
def box(x0, y0, x1, y1, c):
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            px[y][x] = c
# drive body (a slanted top, then the front)
for i in range(6):
    box(4 + i, 8 - i, 29 - i + 5 - 5, 8 - i, SILVER)
box(3, 9, 28, 22, SILVER)
for x in range(3, 29): px[9][x] = WHITE; px[22][x] = BLACK
for y in range(9, 23): px[y][3] = WHITE; px[y][28] = BLACK
box(4, 23, 28, 23, GREY)
# front panel
box(5, 12, 26, 20, GREY)
for x in range(5, 27): px[12][x] = BLACK
for y in range(12, 21): px[y][5] = BLACK
# "32" in white on the panel (3x5 digits, doubled)
DIG = {'3': ['111', '001', '111', '001', '111'], '2': ['111', '001', '111', '100', '111']}
def digit(ch, x0, y0):
    for r, row in enumerate(DIG[ch]):
        for c, b in enumerate(row):
            if b == '1':
                px[y0 + r][x0 + c * 2] = px[y0 + r][x0 + c * 2 + 1] = WHITE
digit('3', 8, 14)
digit('2', 15, 14)
# activity light
box(23, 17, 24, 18, LIME)
img = bytearray()
for y in range(H - 1, -1, -1):
    row = [px[y][x] if px[y][x] is not None else 0 for x in range(W)]
    img += bytes((row[x] << 4) | row[x + 1] for x in range(0, W, 2))
mask = bytearray()
for y in range(H - 1, -1, -1):
    bits = 0
    for x in range(W):
        bits = bits << 1 | (1 if px[y][x] is None else 0)
    mask += struct.pack('>I', bits)
bmp = struct.pack('<IiiHHIIiiII', 40, W, H * 2, 1, 4, 0, len(img) + len(mask), 0, 0, 16, 0)
bmp += b''.join(bytes((b, g, r, 0)) for r, g, b in PAL) + img + mask
ico = struct.pack('<HHH', 0, 1, 1) + struct.pack('<BBBBHHII', W, H, 16, 0, 1, 4, len(bmp), 22) + bmp
open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'fat32cpl.ico'), 'wb').write(ico)
