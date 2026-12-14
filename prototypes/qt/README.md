# Orgness desktop previews

Explore the same sample conversation as an Org outline, a thread or a branch map. Each mode uses Qt 6 Widgets. This standalone preview works offline. It has no file access to your sessions and sends no model requests. Drafts are separate for each node and last until you close the window. Use the copy button to keep a draft.

## Build and run

Use a C++20 compiler, CMake 3.20 or later and Qt 6.4 or later with Widgets and Test. On Ubuntu 24.04 the Qt packages are `qt6-base-dev` and `qt6-qpa-plugins`. Run from the repository root in Linux or a WSLg terminal.

```sh
cmake -S prototypes/qt -B build/qt -DCMAKE_BUILD_TYPE=Release
cmake --build build/qt -j4
ctest --test-dir build/qt --output-on-failure
./build/qt/orgness-preview --view outline
./build/qt/orgness-preview --view thread
./build/qt/orgness-preview --view map
```

The main terminal application builds separately. Use `-DBUILD_TESTING=OFF` for a preview build without Qt Test.

## Try the same task in all three views

1. Search for `SQLite` with Ctrl+F. Press Enter or F3 to visit the next result. Esc clears the search.
2. Select a branch and type a draft. Ctrl+1, Ctrl+2 and Ctrl+3 change the layout while keeping the selected node and draft.
3. Follow both inputs of the merge in the map. Alt+Left and Alt+Right follow document order or search results. The sample text is in Russian.

To render a PNG without a desktop session, use `QT_QPA_PLATFORM=offscreen ./build/qt/orgness-preview --view map --capture map.png`. Add `--compact` for a 920 × 660 window.
