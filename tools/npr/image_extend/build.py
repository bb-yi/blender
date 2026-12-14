# SPDX-FileCopyrightText: 2026 Blender Authors
# SPDX-License-Identifier: GPL-2.0-or-later

"""Build an offline Image Extend study with three local paintings and matching masks.

python build.py porcelain.png koi.png lighthouse.png -o image-extend.html
"""

import argparse
from base64 import b64encode
from io import BytesIO
import json
from pathlib import Path

from PIL import Image, ImageOps


def encode(image):
    data = BytesIO()
    image.save(data, format='WEBP', quality=94, method=5)
    return 'data:image/webp;base64,' + b64encode(data.getvalue()).decode('ascii')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paintings', nargs=3, type=Path)
    parser.add_argument('-o', '--output', type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parent
    assets = []
    for path in args.paintings:
        with Image.open(path) as source:
            image = ImageOps.exif_transpose(source).convert('RGB')
            if abs(image.width / image.height - 16 / 9) > 0.01:
                parser.error(f'{path} must match the 16:9 mask layout')
            frame = image.resize((1920, 1080), Image.Resampling.LANCZOS)
            assets.append(encode(frame))

    page = (root / 'index.html').read_text(encoding='utf-8')
    for name in ('style.css', 'field.js', 'editor.js'):
        page = page.replace('{{' + name + '}}', (root / name).read_text(encoding='utf-8'))
    page = page.replace('{{paintings}}', json.dumps(assets))
    args.output.write_text(page, encoding='utf-8')


if __name__ == '__main__':
    main()
