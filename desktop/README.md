# Orgness Desktop

A native Qt Widgets editor for Orgness sessions on Windows and Linux. It uses the same Org parser, document operations, thread traversal, context assembly, configuration resolver, tool registry, run manager and provider codecs as the Linux terminal application. The two executables can open the same documents. Save before switching editors.

## Build and run

Use CMake 3.20 or newer, a C++20 compiler and Qt 6.4 or newer with Widgets, Network, Multimedia Widgets and Test. Install Python 3 for the Babel integration tests. CMake downloads pinned sources for spdlog and the two Unicode math rendering files used by the terminal client. It also fetches nlohmann_json and curl if required. The Windows build uses Schannel. No web runtime is required.

On Windows, use an x64 Visual Studio developer shell with Ninja and a matching MSVC Qt kit with Qt Multimedia and Qt Image Formats. Example with Qt installed in C:\Qt.

```powershell
$env:PATH = "C:\Qt\6.8.3\msvc2022_64\bin;$env:PATH"
cmake -S . -B build/native -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=C:/Qt/6.8.3/msvc2022_64 -DORGNESS_BUILD_DESKTOP=ON -DORGNESS_BUILD_TUI=OFF
cmake --build build/native
ctest --test-dir build/native --output-on-failure
windeployqt --release build/native/desktop/orgness-gui.exe
& build/native/desktop/orgness-gui.exe
```

On Linux or WSLg, use a Linux Qt kit. On Ubuntu 24.04 the development packages are available as `build-essential cmake qt6-base-dev qt6-multimedia-dev qt6-image-formats-plugins nlohmann-json3-dev libcurl4-openssl-dev python3`. Build from the repository root.

```sh
cmake -S . -B build/native-linux -DCMAKE_BUILD_TYPE=Release -DORGNESS_BUILD_DESKTOP=ON -DORGNESS_BUILD_TUI=OFF
cmake --build build/native-linux -j 4
ctest --test-dir build/native-linux --output-on-failure
./build/native-linux/desktop/orgness-gui
```

Pass a file name to open a session on startup. Use `--smoke` to open and close a temporary window. The desktop tests use temporary documents, a loopback HTTP server and local child processes. Set `ORGNESS_CAPTURE_DIR` to an existing directory to save test screenshots. These include the paths of installed agents.

## Workflow

Use Alt+T to switch between Russian and English. One file holds the session and tabs refer to nodes within it. Click a heading in the tree to open a tab. Use the right panel to review the context, manage tags or mark nodes for a merge. Choosing two nodes and creating MERGE changes the document. Sending is a separate action.

| Key | Action |
| --- | --- |
| Ctrl+O / Ctrl+S / Ctrl+Shift+S | Open, save or save as |
| Ctrl+Shift+N | Start another document |
| Ctrl+P / Alt+H | Recent files and templates from the Orgness configuration directory |
| Ctrl+Shift+F | Search across sessions in the current and configured folders and recent files |
| Ctrl+N / Ctrl+B | Continue or branch |
| Ctrl+Tab / Ctrl+Shift+Tab | Next or previous tab |
| Ctrl+1 / Ctrl+2 | Reading or full Org source |
| Ctrl+F | Search the current document |
| Ctrl+[ / Ctrl+] | Toggle the tree or inspector |
| Alt+Z / Alt+Shift+Z | Undo or redo a document operation |
| Ctrl+, / Alt+G | Settings or API profile assignment |
| Alt+Enter / Ctrl+Enter | Review and confirm a request |
| Ctrl+G | Stop a run and its subagents |
| Alt+U / Alt+R | Toggle plan mode or revert a file checkpoint |
| Alt+L / Alt+E | Edit properties or open the body in an external editor |
| Alt+S / Alt+O | Schedule a node or browse the agenda |
| Alt+A / Alt+P / Alt+I | Attach a file, paste a PNG or toggle image previews |
| Ctrl+R | Review and execute a source block |
| Ctrl+Space | Complete a /skill or @file reference |
| Ctrl+Shift+X | Toggle a checklist item and update progress |
| Space in tree / Alt+M | Mark a node or merge marked nodes |
| Alt+K / Alt+X | Toggle pin or noexport |
| F1 | Open the shortcut list |

Reading mode edits a single body and escapes heading-like input. Org mode edits the entire document, including generated responses and properties. Review edits before saving. Documents use UTF-8. Existing BOM and Windows line endings are preserved. Save checks for changes on disk and offers a copy on conflict. The desktop application stores preferences, recent paths, tabs with persistent node IDs and profile definitions in a user-scoped Orgness/Desktop INI file.

## Providers and boundaries

Choose an installed Codex, Claude Code or Antigravity executable in settings. Sign in with that program. The desktop application starts a fresh process for a confirmed turn and sends the selected transcript. Codex uses app-server with a read-only sandbox, Claude Code uses print mode with tools disabled and Antigravity uses ACP. The client declines permission requests. The working directory follows the session CWD and falls back to the file's directory or the configured session folder. Use trusted folders and check the executable before sending. Agent settings, available models and access depend on the local installation.

Alternatively create an Anthropic Messages, OpenAI Chat or compatible API profile. Shared profiles are read from `orgness/config.org` in the Qt generic configuration directory. File and node directives may override the profile. Check the destination and request body in the confirmation window. Remote endpoints require HTTPS. Local HTTP is allowed on loopback. Enter a key when prompted for that request. The GUI does not save it or run secret lookup commands from the document.

## API runs and permissions

Use Settings → Tools to enable Orgness tools for API profiles. The default is off. Local CLI agents use their own protocols and permission boundaries. A CLI run does not receive the API tool registry. An executable found on PATH still needs its own sign-in.

- Confirm the workspace, model and provider on each request. Expand JSON to see the messages, images and tools. Workspace reads can send file content to the selected provider. Use only a trusted workspace.
- The shared runner handles file and Org tools, interactive questions, subagents, command output, background processes and web tools. Review the action preview before allowing it once or for the open session. Policy rules in shared configuration can also allow or deny an action. Alt+U limits the offered tool set to inspection. Open Activity to stop a specific run, inspect a background process or disable a schedule.
- Linux uses POSIX shell commands and supports the existing Bubblewrap modes when installed. Windows uses cmd.exe for shell commands and job objects for process cleanup. POSIX commands in hooks and MCP definitions may need Windows equivalents. Windows rejects command execution when a Bubblewrap sandbox is required.
- Trust the shared configuration only after reviewing its hooks, MCP server definitions, web settings and key commands. This opt-in permits local programs to run. The profile, provider, URL and key command must match trusted configuration for key lookup. The editor never imports a local CLI session key.
- Enable instructions and memory to add AGENTS.org and memory.org context. Use the slash menu for skills, /plan, /compact, /grill-me and /clear-thread. Optional reply titles use a second API call. Automatic SUMMARY is separately enabled and can incur another API request when the input usage reaches the threshold.

## Scheduling, code and media

Set a SCHEDULED time and optional Org repeater in the calendar. A DEADLINE appears in the agenda. To send a scheduled request, save the document, choose the scheduled run action on a USER or MERGE node and confirm the preview. The authorization is held in memory while this session is open. Reopening a file alone cannot send requests. The scheduler waits for a clean document and an idle runner, records the trigger before sending, stops on a conflicting save and disarms a changed request. Reconfirm after changes. There is no background daemon.

Babel uses local interpreters and compilers on PATH, with the permissions of your account. Check the source, header arguments and working directory before running. Alt+E uses VISUAL or EDITOR, with a graphical fallback. Use an editor that opens a separate window. Return to Orgness to import the saved text.

Reading view renders Org tables, code, diffs and Unicode math. Qt highlighting uses lexical patterns. Image thumbnails in the session directory require preview permission. Open a file link to inspect text or play supported media through Qt Multimedia. Video decoding depends on the deployed backend and host codecs. Space toggles playback, [ and ] seek, M toggles audio and Enter switches fullscreen.

New attachments are copied to the session artifacts folder. For API requests, the image checkbox controls inclusion for the open session. Check the file list and preview before sending. Supported image types are PNG, JPEG, GIF and WebP, up to 10 MiB each and four per user message. Other links remain text.
