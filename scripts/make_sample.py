#!/usr/bin/env python3
"""Create a deterministic 640x480 JPEG chart for the M0 server test."""

from PIL import Image, ImageDraw

image = Image.new("RGB", (640, 480), (28, 39, 55))
draw = ImageDraw.Draw(image)

# A smooth gradient plus edges, fine lines, and text makes scaling artifacts easy to spot.
for y in range(480):
    color = (int(30 + y * 0.22), int(75 + y * 0.16), int(125 + y * 0.12))
    draw.line((0, y, 639, y), fill=color)

draw.rectangle((42, 42, 302, 302), outline=(245, 220, 105), width=5)
draw.ellipse((370, 55, 570, 255), fill=(185, 75, 72), outline=(255, 245, 225), width=5)
for x in range(30, 620, 12):
    draw.line((x, 340, x, 445), fill=(238, 238, 230), width=1)
draw.text((42, 430), "ENHANCE CAM / 640 x 480", fill=(255, 255, 255))
image.save("sample-640x480.jpg", format="JPEG", quality=92, optimize=True)
print("Wrote sample-640x480.jpg (640x480 JPEG)")
