# typstpreviewpart — live Typst preview KPart for Kate

A small `KParts::ReadOnlyPart` plugin that embeds a live [tinymist][tinymist]
preview in Kate's **Document Preview** pane, with bidirectional scroll sync
between the editor and the preview.

Tested with Kate / KF6 on Fedora Linux 45, with tinymist 0.15.14.

## Features

- Renders `.typ` documents in Kate's Document Preview pane using
  `QWebEngineView` and `tinymist preview`.
- Maps Kate's temporary preview copy (`/tmp/kate-preview-XXXXXX.typ`) back to
  the real open document via the KTextEditor API, so relative paths such as
  `image("fig/plot.svg")` resolve.
- Starts or reuses a `tinymist preview --no-open` server on tinymist's default
  address (`127.0.0.1:23625` data plane, `127.0.0.1:23626` control plane).
- **Live unsaved updates**: modified Kate buffers are synced to tinymist's
  in-memory VFS, so the preview updates as you type without saving. Saving or
  closing a document removes its shadow so disk changes take over again.
- **Editor → preview sync**: clicking or moving the cursor in the editor jumps
  the preview to the corresponding rendered position. Plain wheel scrolling in
  the editor does not move the preview.
- **Preview → editor sync**: clicking text in the preview jumps the editor to
  the source location, centers the view around that line, and briefly
  highlights the line.
- Keeps the preview scroll position stable across tinymist's re-renders.

## Requirements

- Kate with KF6 KParts and KTextEditor
- Qt 6: Widgets, Network, WebEngineWidgets, WebSockets
- KF6: KParts, CoreAddons, I18n, TextEditor
- [tinymist][tinymist] on `PATH` (`tinymist preview` must work from a shell)
- CMake 3.16+ and a C++17 compiler

The metadata declares `MimeTypes=[text/vnd.typst]` and `InitialPreference=100`,
so `KParts::PartLoader` prefers this part over `katepart` and `okularpart`,
which also claim `text/vnd.typst` through `text/plain` inheritance.

## Build and install

Install the development dependencies first. Package names vary by
distribution; on Fedora:

```bash
sudo dnf install cmake gcc-c++ \
  qt6-qtbase-devel qt6-qtwebengine-devel qt6-qtwebsockets-devel \
  kf6-kparts-devel kf6-kcoreaddons-devel kf6-ki18n-devel kf6-ktexteditor-devel
```

On Debian/Ubuntu, the equivalent packages include `qt6-base-dev`,
`qt6-webengine-dev`, `qt6-websockets-dev`, `libkf6parts-dev`,
`libkf6coreaddons-dev`, `libkf6i18n-dev`, and `libkf6texteditor-dev`.

Build and install the plugin:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib64
cmake --build build -j"$(nproc)"
sudo cmake --install build
```

On distributions where the Qt 6 plugin directory is not
`/usr/lib64/qt6/plugins`, adjust `CMAKE_INSTALL_LIBDIR` or copy the built
`typstpreviewpart.so` into `$(qtpaths6 --plugin-dir)/kf6/parts/`.

Restart Kate, open a `.typ` file, and enable **View → Tool Views → Document
Preview**. If the preview does not appear, check that the **Document Preview**
plugin is enabled under **Settings → Configure Kate → Application → Plugins**
and set the preview type to **Typst Preview**.

## Usage notes

- Unsaved edits to open Kate documents are sent to tinymist as memory files
  and render live. External tools reading the file from disk still see the last
  saved version until you save.
- The PID file `/tmp/kate-typst-preview-<uid>.pid` and log
  `/tmp/kate-typst-preview-<uid>.log` track the preview server. A server
  started by the part is stopped when the part is destroyed (for example when
  Kate exits or switches to a non-Typst document).
- Set `KATE_TYPST_PREVIEW_DEBUG=1` in Kate's environment to print timestamped
  `sync:` debug lines to stderr.

## How it works

When Kate previews a `.typ` document, the part:

1. Opens a `QWebEngineView` on tinymist's preview page
   (`http://127.0.0.1:23625/`) and injects a small scroll-guard script.
2. Connects to tinymist's control-plane WebSocket
   (`ws://127.0.0.1:23626`, where the first connection is the "editor") to
   exchange scroll-sync messages with tinymist.
3. Watches `KTextEditor::View::cursorPositionChanged` for editor-side jumps.

### Scroll sync details

- **Editor → preview**: the part debounces cursor changes for 100 ms and sends
  `{"event":"panelScrollTo","filepath":...,"line":...,"character":...}`.
  tinymist maps a cursor to a rendered position only when the cursor sits on a
  text leaf, so `refineSyncColumn()` nudges markup positions (such as the `=`
  of a heading) onto a nearby letter or digit on the same line. The preview is
  also re-synced to the current cursor when the page finishes loading and
  after every successful compile.
- **Preview → editor**: clicking in the preview makes tinymist send
  `{"event":"editorScrollTo","filepath":...,"start":[line,col],"end":...}`.
  The part activates the matching document/view (opening included files that
  are not open yet), moves the cursor there, centers the view around that
  line, and highlights the line for about 1.6 seconds.
- **Scroll guard**: tinymist's standalone preview re-renders its SVG after
  resolving a jump (and when its scroll handler fires). Replacing the SVG can
  reset the scroll container to the top, and an unsuppressed scroll event
  starts a feedback loop that makes the preview flicker between two positions.
  The injected `QWebEngineScript` remembers the last programmatic scroll target
  and restores it if a re-render wipes it out, while suppressing the
  frontend's scroll-driven re-render until the user interacts
  (wheel/mouse/touch/key).
- `panelScrollTo` messages make tinymist's render actor produce an incremental
  frame.
- **Unsaved-buffer sync**: when the control-plane connection receives
  `syncEditorChanges`, the part replies with `syncMemoryFiles` containing every
  modified open local document. `Document::textChanged` sends an
  `updateMemoryFiles` message immediately with the current buffer text. Saving,
  closing, or reverting a document to unmodified sends `removeMemoryFiles`,
  letting tinymist's file watcher follow the on-disk file again. An empty
  `syncMemoryFiles` reply is skipped to avoid an extra recompile on connect.
- **Page paint containment**: the part injects a small style rule,
  `.typst-page { content-visibility: auto; }`, so Chromium skips layout and
  painting for pages outside the viewport. Without it, every SVG update in a
  long document repaints the whole document and adds ~100 ms of visible
  latency.

## Uninstall

```bash
sudo rm /usr/lib64/qt6/plugins/kf6/parts/typstpreviewpart.so
```

Replace the path with your Qt 6 plugin directory if different.

## License

MIT — see [LICENSE](LICENSE).

[tinymist]: https://github.com/Myriad-Dreamin/tinymist
