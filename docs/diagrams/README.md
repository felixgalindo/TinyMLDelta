# Diagrams

Each diagram is one `.drawio.svg` file: GitHub shows it as an image, and
draw.io opens it for editing, because the SVG embeds the diagram. Open one in:

- the draw.io desktop app or [diagrams.net](https://app.diagrams.net) (File →
  Open), or
- the **Draw.io Integration** VS Code extension (`hediet.vscode-drawio`),
  which edits `.drawio.svg` files in place.

There is no separate source file to keep in step: save the `.drawio.svg`.

## Diagrams

| File | Shows | Shown in |
|------|-------|----------|
| [`system-architecture.drawio.svg`](system-architecture.drawio.svg) | PatchGen off the device, the transport, the patch in RAM, the core, the two slots and the marker, and the inference engine reading the active slot. | README (Architecture) |
| [`patch-apply-flow.drawio.svg`](patch-apply-flow.drawio.svg) | The order of the core's checks and writes for a COPY/ADD patch, the status each check returns, and which steps write. | README (Architecture) |
| [`wire-format.drawio.svg`](wire-format.drawio.svg) | The COPY/ADD format: header fields, metadata TLVs, COPY and ADD records, the CRC-32 trailer. | README, [../wire-format.md](../wire-format.md) |
| [`flash-layout.drawio.svg`](flash-layout.drawio.svg) | What an update needs in flash and RAM, and what it erases and writes. | README, [../porting-guide.md](../porting-guide.md) |
| [`update-lifecycle.drawio.svg`](update-lifecycle.drawio.svg) | An update from patch received to flipped, the failure paths, and the trial step roadmap 4.4 plans. | [../porting-guide.md](../porting-guide.md) |
| [`copy-add-format.drawio.svg`](copy-add-format.drawio.svg) | Positional chunks against COPY/ADD records for the same update. | [../architecture-updates.md](../architecture-updates.md) |
| [`capability-envelope.drawio.svg`](capability-envelope.drawio.svg) | The four provisioning levers and what each unlocks. | [../capability-envelope.md](../capability-envelope.md) |
| [`io-schema-lifecycle.drawio.svg`](io-schema-lifecycle.drawio.svg) | The I/O schema carried with the model, and the app's re-sync after an apply. | [../io-schema-integration.md](../io-schema-integration.md) |

## Conventions

`tests/python/test_diagrams.py` checks all of these but the last:

- **Plain-text labels.** Turn off "Formatted Text" (`html=0`) and "Word Wrap",
  and break lines by hand. HTML labels make draw.io add a PNG copy of each
  label, which makes the file many times larger.
- **A white background** (File → Properties → Background), so a diagram reads
  in a dark theme.
- **Uncompressed** (File → Properties → uncheck Compressed), so the labels
  can be searched and checked.
- **Shown where it is used:** each diagram is an image in the README or a
  document in `docs/`.
- **Numbers come from the code.** The wire-format diagram's header size,
  trailer size, opcodes, encodings and header fields are checked against
  PatchGen and `tinymldelta_internal.h`.
- **One concept per diagram**; keep them small enough to read on GitHub.

To export from the command line instead, from a `.drawio` working file:

```bash
/Applications/draw.io.app/Contents/MacOS/draw.io --export --format svg \
  --embed-diagram --uncompressed -o name.drawio.svg name.drawio
```
