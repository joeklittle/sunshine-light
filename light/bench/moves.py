# Repeats each movement for so many pictures, for "bench exact":  moves.py 8 0:44 30:-52
import sys

print(','.join(','.join(m.split(':') * int(sys.argv[1])) for m in sys.argv[2:]))
