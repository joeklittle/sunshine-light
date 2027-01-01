# The test program

`bench` runs Sunshine's own code for capture, conversion and encoding, without network and without a client. It is linked from
the same object files as `sunshine.exe`. The frame rates, the delays and the comparison of the pictures in this repository come from
it. The table about the picture quality and a few single times were made with other small tools that aren't included.

It is a tool for developers and was only used with one card. Don't run it during a stream.

## Build

With the same tools as for Sunshine itself (see [building.md](../../docs/building.md)), in the MSYS2 UCRT64 shell:

```bash
cmake -B build -G Ninja -S . -DBUILD_DOCS=OFF -DBUILD_TESTS=OFF \
  -DCMAKE_PROJECT_Sunshine_INCLUDE="$(cygpath -m "$PWD")/light/bench/include.cmake"
ninja -C build bench
```

It needs the shaders for the conversion of the colours and test pictures in the folder where it is started:

```bash
mkdir try
cp build/bench.exe light/bench/*.py try/
cp -r src_assets/windows/assets try/
cd try
python pictures.py <screenshot.png>      # makes pics.bin
```

Take a screenshot of your own, preferably of a game with many details. The pictures that the published numbers were measured with
aren't included, because they show a commercial game. The scripts need Python 3, `pictures.py` also numpy, and both `pictures.py`
and `sums.py` call ffmpeg.

## How many frames per second get through

The card has to be busy while you measure, otherwise the numbers look better than in a game. In one window:

```bash
LOADDRAW=1 LOADPIECE=4 LOADSTEPS=40 ./bench load 60 80      # 60 seconds, 80% busy, draws in pieces of 4 ms
```

Meanwhile in another one:

```bash
./bench rates 3 120 fps=120 rate=119000 film=1 versions=012
```

This sends 120 new pictures per second through normal Sunshine (0), through the lighter version with one unit (1) and through the
one with both units (2), 3 seconds each, and prints the frames per second and the delay. For "normal Sunshine" the program uses
Sunshine's usual way with the copy and FFmpeg's encoder including the statistics. `film=1` takes the moving test pictures instead
of the desktop, so the refresh rate of your screen doesn't matter.

The load stops if the card takes more than 200 W or gets hotter than 88 degrees, and then the numbers of that run are worthless. Look
at the column "load/s", it has to stay the same. If your card normally takes more, change the limits in `bench.cpp`.

## Is every picture right

```bash
./bench exact 128 "$(python moves.py 8 0:0 0:44 0:-64 30:62 200:0)" test pic=0 fps=144 rate=171000
python sums.py test
```

The first line encodes 128 pictures that move by these distances (to the side : down, 8 pictures each) and writes the stream and
a check sum of what both encoders have as their reference picture. The second one decodes the stream with ffmpeg and compares
every picture with that, pixel by pixel. `spoil=20` puts wrong lines beyond the seam after picture 20, to see that the test
notices it.

All other tests and options are listed at the top of [`bench.cpp`](bench.cpp) and [`exact.cpp`](exact.cpp).
