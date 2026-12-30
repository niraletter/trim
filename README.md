# Trim

A dead simple video editor (fork of omacut) for Linux and Windows.

Open a video, trim either end, split it into clips, remove unwanted parts, combine multiple videos in any order, preview your edit, and export to MP4. Built with **Qt Quick (QML)** and **ffmpeg**.

## Downloads

Prebuilt binaries are available on the [Releases](https://github.com/niraletter/trim/releases) page:

- **Linux (AppImage):** `Trim-linux-x86_64.AppImage` (portable across Linux distributions)
- **Fedora (x86_64):** `trim-fedora-x86_64.tar.gz`
- **Windows (x86_64):** `trim-windows-x86_64.zip`

## Usage

- **Double-click a clip** to split it at that point.
- **Drag a handle** to trim a clip (dragging back over dimmed footage restores it).
- **Double-click a split line** to rejoin adjacent pieces.
- **Hold and drag a clip** to reorder it.
- **Hover a clip** and click **x** to remove it.
- **Click +** to insert another video after the current clip.

### Shortcuts

| Key | Action |
| --- | --- |
| `Space` | Play / pause |
| `0` - `9` | Jump to 0% - 90% |
| `Left` / `Right` | Step 1s (`Shift` for 5s, `Alt` for 1 frame) |
| `[` / `]` | Jump to previous / next clip edge |
| `S` | Split clip at playhead |
| `X` / `Delete` | Remove clip under playhead |
| `Alt+[` / `Alt+]` | Move clip earlier / later |
| `Ctrl+Space` / `Ctrl+Shift+Space` | Trim clip start / end to playhead |
| `Ctrl+Z` / `Ctrl+Shift+Z` | Undo / redo |
| `Z` | Zoom to clip / zoom out |
| `F` | Save current frame as PNG |
| `Ctrl+O` / `Ctrl+Shift+O` | Open video / add video |
| `Ctrl+S` | Export MP4 |
| `Q` | Quit |
| `?` | Toggle shortcuts overlay |

## Theme

You can override the default accent color at runtime by setting `accent = "#hex"` in `~/.config/trim/theme/colors.toml`.

## Build from Source

Requires a C++17 compiler, `cmake`, Qt 6 (`Core`, `Gui`, `Qml`, `Quick`, `QuickControls2`, `Multimedia`), and `ffmpeg` / `ffprobe` on your `PATH`.

### Fedora

```bash
sudo dnf install cmake gcc-c++ qt6-qtbase-devel qt6-qtdeclarative-devel qt6-qtmultimedia-devel ffmpeg
bin/build
```

This produces `build/trim`. To install system-wide:

```bash
sudo cmake --install build --prefix /usr/local
```

### Tests

```bash
bin/test
```

## License

This project is licensed under the [MIT License](LICENSE).
