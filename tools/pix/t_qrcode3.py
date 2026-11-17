"""The board's download-code generator (firmware/pix/src/app/qrcode3.h) against the reference (qr_catalog.py, qr_catalog.csv):
for every catalogue row the payload it makes from (group, number) must be the row's payload, the module matrix it draws must be
qr_catalog.encode(payload, mask 0), and the camera frame of the last one must hold that matrix at 4 pixels a module.

    python t_qrcode3.py [work folder]

Compiles a small test program with zig (python -m ziglang), as the PC builds of the core are."""
import csv, os, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import qr_catalog

TEST = r'''
#include <stdio.h>
#include <stdlib.h>
#include "qrcode3.h"
int main(int argc, char **argv) {
  static uint8_t m[qr3::SIZE][qr3::SIZE], p[qr3::PAYLOAD_BYTES], f[320 * 240 * 2];
  FILE *in = fopen(argv[1], "r");
  int group, number;
  while (in && fscanf(in, "%d %d", &group, &number) == 2) {
    qr3::downloadPayload(group, number, p);
    qr3::encode(p, qr3::PAYLOAD_BYTES, m);
    for (int i = 0; i < qr3::PAYLOAD_BYTES; i++) printf("%02x", p[i]);
    printf(" ");
    for (int y = 0; y < qr3::SIZE; y++) for (int x = 0; x < qr3::SIZE; x++) putchar('0' + m[y][x]);
    printf("\n");
  }
  qr3::frame(m, f);
  FILE *o = fopen(argv[2], "wb"); fwrite(f, 1, sizeof f, o); fclose(o);
  return 0;
}
'''


def main():
    work = sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp(prefix='t_qrcode3_')
    os.makedirs(work, exist_ok=True)
    src = os.path.join(work, 't_qrcode3.cpp'); exe = os.path.join(work, 't_qrcode3.exe')
    open(src, 'w').write(TEST)
    inc = os.path.normpath(os.path.join(HERE, '..', '..', 'firmware', 'pix', 'src', 'app'))
    r = subprocess.run([sys.executable, '-m', 'ziglang', 'c++', '-O1', '-w', '-I', inc, '-o', exe, src], capture_output=True, text=True)
    if r.returncode or not os.path.exists(exe):
        print(r.stderr[-2000:]); sys.exit('the test program did not compile')
    rows = list(csv.DictReader(open(os.path.join(HERE, 'qr_catalog.csv'), encoding='utf-8')))
    lst = os.path.join(work, 'items.txt'); yuv = os.path.join(work, 'last.yuv')
    open(lst, 'w').write(''.join('%s %s\n' % (r_['group'], r_['number']) for r_ in rows))
    out = subprocess.run([exe, lst, yuv], capture_output=True, text=True).stdout.split('\n')
    bad_payload = bad_modules = 0; last = None
    for row, line in zip(rows, out):
        hexp, mods = line.split()
        bad_payload += hexp != row['payload_hex']
        ref = qr_catalog.encode(bytes.fromhex(row['payload_hex']), 0)
        refs = ''.join(str(int(bool(v))) for r_ in ref for v in r_)
        bad_modules += refs != mods
        last = refs
    f = open(yuv, 'rb').read(); bad_frame = len(f) != 320 * 240 * 2
    x0, y0 = (320 - 29 * 4) // 2, (240 - 29 * 4) // 2
    for y in range(240):
        for x in range(320):
            mx, my = (x - x0) // 4, (y - y0) // 4
            dark = x >= x0 and y >= y0 and mx < 29 and my < 29 and last[my * 29 + mx] == '1'
            if f[(y * 320 + x) * 2] != (0 if dark else 255) or f[(y * 320 + x) * 2 + 1] != 128: bad_frame = True
    print('%d catalogue rows (%d lines from the program): payloads that differ %d, module matrices that differ from '
          'qr_catalog.encode(payload, mask 0) %d, the last one\'s camera frame %s' % (len(rows), len([l for l in out if l]), bad_payload, bad_modules, 'WRONG' if bad_frame else 'right'))
    sys.exit(1 if bad_payload or bad_modules or bad_frame or len([l for l in out if l]) != len(rows) else 0)


if __name__ == '__main__':
    main()
