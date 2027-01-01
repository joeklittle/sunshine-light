"""Takes the request for statistics out of FFmpeg's AMD encoder.

FFmpeg asks AMD's encoder for statistics with every picture (amfenc.c, STATISTICS_FEEDBACK = 1). It turns them into
an average quality number that Sunshine never reads. On the tested card they cost about 0.15 ms per picture in the part
of the card that draws games, whatever the picture size. FFmpeg has no option for it.

The names of the request (H.264, HEVC, AV1) get replaced by names that AMD's encoder does not know. It ignores
unknown names, and FFmpeg copes with missing statistics (average_qp stays -1, no side data).

Usage: python no-statistics.py <libavcodec.a>      keeps the library from before beside it as "<name>.original"
"""
import pathlib
import shutil
import sys

OLD = "StatisticsFeedback\0".encode("utf-16-le")  # with the end mark, so "StatisticsFeedbackAvgQP" stays
NEW = "StatisticsDisabled\0".encode("utf-16-le")
assert len(OLD) == len(NEW)

path = pathlib.Path(sys.argv[1])
data = path.read_bytes()
if data.count(OLD) == 0 and data.count(NEW) == 3:
    print("already done")
    sys.exit(0)
if data.count(OLD) != 3 or data.count(NEW) != 0:
    sys.exit(f"not touched: expected 3 places, found {data.count(OLD)}")
backup = path.with_name(path.name + ".original")
if not backup.exists():
    shutil.copy2(path, backup)
path.write_bytes(data.replace(OLD, NEW))
changed = path.read_bytes()
assert len(changed) == len(data) and changed.count(NEW) == 3
print(f"done: 3 names replaced in {path}, original kept as {backup.name}")
