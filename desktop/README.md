# Orgness Desktop

A native Qt Widgets editor for Orgness sessions on Windows and Linux. It uses the same Org parser, document operations, thread traversal, context assembly, configuration resolver and provider codecs as the Linux terminal application. The two executables can open the same documents. Save before switching editors.

## Build and run

Use CMake 3.20 or newer, a C++20 compiler and Qt 6.4 or newer with Widgets, Network and Test. The build looks for nlohmann_json 3.11 or newer and can download a pinned release if needed. No web runtime is required.

On Windows, use an x64 Visual Studio developer shell with Ninja and a matching MSVC Qt kit. Example with Qt installed in C:\Qt.

```powershell
$env:PATH = "C:\Qt\6.8.3\msvc2022_64\bin;$env:PATH"
cmake -S . -B build/native -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=C:/Qt/6.8.3/msvc2022_64 -DORGNESS_BUILD_DESKTOP=ON -DORGNESS_BUILD_TUI=OFF
cmake --build build/native
ctest --test-dir build/native --output-on-failure
windeployqt --release build/native/desktop/orgness-gui.exe
& build/native/desktop/orgness-gui.exe
```

On Linux or WSLg, use a Linux Qt kit. On Ubuntu 24.04 the development packages are available as `build-essential cmake qt6-base-dev nlohmann-json3-dev`. Build from the repository root.

```sh
cmake -S . -B build/native-linux -DCMAKE_BUILD_TYPE=Release -DORGNESS_BUILD_DESKTOP=ON -DORGNESS_BUILD_TUI=OFF
cmake --build build/native-linux -j 4
ctest --test-dir build/native-linux --output-on-failure
./build/native-linux/desktop/orgness-gui
```

Pass a file name to open a session on startup. Use `--smoke` to open and close a temporary window. The desktop tests use temporary documents, a loopback HTTP server and local child processes. Set `ORGNESS_CAPTURE_DIR` to an existing directory to save test screenshots. These include the paths of installed agents.

## Workflow

The current interface is in Russian. One file holds the session and tabs refer to nodes within it. Click a heading in the tree to open a tab. Use the right panel to review the context, manage tags or mark nodes for a merge. Choosing two nodes and creating MERGE changes the document. Sending is a separate action.

| Key | Action |
| --- | --- |
| Ctrl+O / Ctrl+S / Ctrl+Shift+S | Open, save or save as |
| Ctrl+Shift+N | Start another document |
| Ctrl+P | Find recent sessions and Org files in the current folder |
| Ctrl+N / Ctrl+B | Continue or branch |
| Ctrl+Tab / Ctrl+Shift+Tab | Next or previous tab |
| Ctrl+1 / Ctrl+2 | Reading or full Org source |
| Ctrl+F | Search the current document |
| Ctrl+[ / Ctrl+] | Toggle the tree or inspector |
| Alt+Z / Alt+Shift+Z | Undo or redo a document operation |
| Ctrl+, / Alt+G | Settings or API profile assignment |
| Alt+Enter | Review and confirm a request |

Reading mode edits a single body and escapes heading-like input. Org mode edits the entire document, including generated responses and properties. Review edits before saving. Documents use UTF-8. Existing BOM and Windows line endings are preserved. Save checks for changes on disk and offers a copy on conflict. The desktop application stores preferences, recent paths, tabs with persistent node IDs and profile definitions in a user-scoped Orgness/Desktop INI file.

## Providers and boundaries

Choose an installed Codex, Claude Code or Antigravity executable in settings. Sign in with that program. The desktop application starts a fresh process for a confirmed turn and sends the selected transcript. Codex uses app-server with a read-only sandbox, Claude Code uses print mode with tools disabled and Antigravity uses ACP. The client declines permission requests. The working directory is the session's directory, or the home directory for a new file. Use trusted folders and check the executable before sending. Agent settings, available models and access depend on the local installation.

Alternatively create an Anthropic Messages, OpenAI Chat or compatible API profile. Shared profiles are read from `orgness/config.org` in the Qt generic configuration directory. File and node directives may override the profile. Check the destination and request body in the confirmation window. Remote endpoints require HTTPS. Local HTTP is allowed on loopback. Enter a key when prompted for that request. The GUI does not save it or run secret lookup commands from the document.

The GUI handles text requests, manual SUMMARY, scheduling metadata and an agenda. The Linux terminal client still provides unattended scheduling, the Orgness tool runner, MCP, subagents, hooks, Babel execution, checkpoints and media attachments. The desktop client does not execute those workflows or load linked files on open.
