"""Draws assets/icon.svg into assets/icon.bmp and icon_f.bmp (selected), 100x100
and gray. The lines are as thick as in the menu of PocketBook, 3 of 100 points.
Usage: python scripts/make-icon.py [FILE.png]   (needs Pillow and rsvg-convert)"""
import io
import os
import subprocess
import sys

from PIL import Image, ImageOps

assets = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "assets")
png = subprocess.run(["rsvg-convert", "-w", "100", "-h", "100", os.path.join(assets, "icon.svg")],
                     check=True, stdout=subprocess.PIPE).stdout
icon = Image.open(io.BytesIO(png)).convert("L")
icon.save(os.path.join(assets, "icon.bmp"))
ImageOps.invert(icon).save(os.path.join(assets, "icon_f.bmp"))
if len(sys.argv) > 1:
    icon.save(sys.argv[1], optimize=True)
