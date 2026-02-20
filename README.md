# audio-spectrum (C++ CLI)

 
## Requirements

- C++ compiler (`clang++`/`g++`)
- `ffmpeg` and `ffprobe` in `PATH`

## Build

```bash
make
```

## Usage

```bash
./audio-spectrum <input_audio>
```

### Options

- `-o <file>`: output video file (default `spectrum_video.mp4`)
- `-f <fps>`: frames per second (default `30`)
- `-d <seconds>`: duration (default `0`, full audio)
- `-b <bars>`: number of bars (default `32`)
- `-c <scheme>`: color scheme
- `-t <type>`: visualization type
- `--bg <color>`: background color
- `-w <pixels>`: width (default `1280`)
- `-H, --height <pixels>`: height (default `720`)
- `--method <fast|parallel>`: frame generation mode

### Color Schemes

`rainbow`, `fire`, `ocean`, `purple`, `neon`, `monochrome`, `sunset`, `forest`, `ice`, `lava`, `retro`, `cosmic`, `pastel`, `matrix`, `white`

### Visualization Types

`bars`, `circular`, `wave`, `radial`, `line`, `dots`, `mirror`, `spiral`

### Background Colors

`green`, `blue`, `magenta`, `black`, `white`, `gray`

## Example

```bash
./audio-spectrum song.mp3 -o out.mp4 -f 60 -b 64 -c fire -t circular --bg black
```
