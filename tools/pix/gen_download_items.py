"""Writes firmware/pix/src/app/download_items.h from qr_catalog.csv: the download catalogue's items by group, each with its group
and number (all a code holds: README "Download codes") and its name, in the order of the catalogue's pages (by name). The two code
pictures that are on no page (the toy refuses them) are left out.

    python gen_download_items.py"""
import csv, os
HERE = os.path.dirname(os.path.abspath(__file__))
GROUPS = [('meals', 'Meals'), ('snacks', 'Snacks'), ('items', 'Items'), ('accessories', 'Accessories'), ('furniture', 'Furniture'),
          ('livings', 'Living rooms'), ('special', 'Special')]


def main():
    rows = [r for r in csv.DictReader(open(os.path.join(HERE, 'qr_catalog.csv'), encoding='utf-8')) if r['page']]
    out = ['// Made by tools/pix/gen_download_items.py from tools/pix/qr_catalog.csv: do not edit. The Pix\'s download catalogue, %d items.' % len(rows),
           '#pragma once', '#include <stdint.h>', '',
           'struct DownloadItem {', '  uint8_t group, number;  // what the item\'s code says (qrcode3.h)', '  const char *name;', '};',
           'struct DownloadGroup {', '  const char *name;', '  uint16_t first, count;  // its items in DOWNLOAD_ITEMS', '};', '',
           'static const DownloadItem DOWNLOAD_ITEMS[] = {']
    groups = []; n = 0
    for page, label in GROUPS:
        items = sorted((r for r in rows if r['page'] == page), key=lambda r: r['name'].strip().lower())
        groups.append((label, n, len(items)))
        for r in items:
            name = r['name'].strip().replace('\\', '\\\\').replace('"', '\\"')
            out.append('    {%d, %d, "%s"},' % (int(r['group']), int(r['number']), name))
        n += len(items)
    out += ['};', '', 'static const DownloadGroup DOWNLOAD_GROUPS[] = {']
    out += ['    {"%s", %d, %d},' % g for g in groups]
    out += ['};', 'constexpr int DOWNLOAD_GROUP_COUNT = %d, DOWNLOAD_ITEM_COUNT = %d;' % (len(groups), n), '']
    path = os.path.normpath(os.path.join(HERE, '..', '..', 'firmware', 'pix', 'src', 'app', 'download_items.h'))
    open(path, 'w', encoding='utf-8', newline='\n').write('\n'.join(out))
    print('%s: %d items in %d groups: %s' % (path, n, len(groups), ', '.join('%s %d' % (g[0], g[2]) for g in groups)))


if __name__ == '__main__':
    main()
