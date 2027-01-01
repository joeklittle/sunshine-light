"""Decodes the streams of "bench exact" and "bench last" with ffmpeg and compares every picture with the reference picture
that both encoders had.

Usage: python sums.py <name> ...      reads <name>.hevc and <name>.sums
"""
import subprocess
import sys


def check(name):
    command = ['ffmpeg', '-v', 'error', '-i', name + '.hevc', '-pix_fmt', 'p010le', '-fps_mode', 'passthrough', '-f', 'framemd5', '-']
    decoder = subprocess.run(command, capture_output=True, text=True)
    seen = [line.split(',')[-1].strip() for line in decoder.stdout.splitlines() if line and not line.startswith('#')]
    lines = [line.split() for line in open(name + '.sums')]
    written = [int(line[1]) for line in lines if line[0] == '#']
    wanted = [line for line in lines if line[0] != '#']
    bad = [int(number) for number, value in wanted if int(number) >= len(seen) or seen[int(number)] != value]
    good = wanted and not bad and not decoder.stderr.strip() and (not written or written[0] == len(seen))
    print(f'{"GOOD" if good else "BAD "} {name}: {len(seen)} pictures decoded, {len(wanted)} compared, '
          f'{len({value for _, value in wanted})} different ones, {len(bad)} not equal', *bad[:12])
    if decoder.stderr.strip():
        print('     the decoder says:', decoder.stderr.strip()[:300])
    return good


sys.exit(0 if all([check(name) for name in sys.argv[1:]]) else 1)
