"""Makes the test pictures pics.bin from a screenshot of your own: 12 pictures of 3840x2160 with 10 bits (P010), moved
sideways by 56 points each. Take one of a game with many details. Needs numpy and ffmpeg.

Usage: python pictures.py <screenshot.png>
"""
import subprocess
import sys

import numpy

WIDTH, HEIGHT = 3840, 2160
command = ['ffmpeg', '-v', 'error', '-i', sys.argv[1], '-frames:v', '1', '-vf', f'scale={WIDTH}:{HEIGHT}',
           '-pix_fmt', 'gray10le', '-f', 'rawvideo', '-']
raw = subprocess.run(command, capture_output=True, check=True).stdout
brightness = numpy.frombuffer(raw, numpy.uint16).reshape(HEIGHT, WIDTH) << 6
no_colours = numpy.full((HEIGHT // 2, WIDTH), 512 << 6, numpy.uint16)  # the tests make their own
with open('pics.bin', 'wb') as file:
    for number in range(12):
        file.write(numpy.roll(brightness, -56 * number, axis=1).tobytes())
        file.write(no_colours.tobytes())
print('pics.bin is ready')
