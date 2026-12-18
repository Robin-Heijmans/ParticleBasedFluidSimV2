"""Tile screenshots into one montage PNG (needs Pillow: pip install pillow).
Usage: python DemoGymMontage.py <out.png> <img1.png> [<img2.png> ...] [--cols 3] [--width 640] [--labels "Overview,Volcano,..."]"""
import sys, argparse
from PIL import Image, ImageDraw

ap = argparse.ArgumentParser()
ap.add_argument("out"); ap.add_argument("images", nargs="+")
ap.add_argument("--cols", type=int, default=3); ap.add_argument("--width", type=int, default=640); ap.add_argument("--labels", default="")
args = ap.parse_args()
labels = args.labels.split(",") if args.labels else []
ims = [Image.open(p).convert("RGB") for p in args.images]
w = args.width; h = int(w * ims[0].height / ims[0].width)
rows = (len(ims) + args.cols - 1) // args.cols
sheet = Image.new("RGB", (args.cols * w, rows * h), (20, 20, 20))
d = ImageDraw.Draw(sheet)
for i, im in enumerate(ims):
    x, y = (i % args.cols) * w, (i // args.cols) * h
    sheet.paste(im.resize((w, h)), (x, y))
    if i < len(labels):
        d.rectangle([x, y, x + 8 * len(labels[i]) + 12, y + 20], fill=(0, 0, 0)); d.text((x + 6, y + 4), labels[i], fill=(255, 255, 255))
sheet.save(args.out)
print("montage", args.out, sheet.size)
