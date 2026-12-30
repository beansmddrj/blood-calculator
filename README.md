# Blood Calculator

> A Windows 11 Calculator parody powered by **Blood `0.0.28`**, wrapped in a standalone WebView2 desktop host—complete with a multi-palette theme cycler and zero telemetry.

## What It Is

- **Three parity modes:** Standard (immediate execution, percent rules, repeated `=`), Scientific (precedence, parentheses, left-associative `^`), and Programmer (truncating division, QWORD wraparound)
- **Honest error semantics:** Distinct handling for `1 / 0` (`Cannot divide by zero`), `0 / 0` (`Result is undefined`), and domain errors (`Invalid input`)
- **5-palette theme cycler:** `Obsidian`, `Slate`, `Parchment`, `Forest`, and `Terminal Amber` with CSS variable export, ANSI terminal output, and cookie-backed persistence across port changes
- **Standalone desktop `.exe`:** Embedded WebView2 host (`host/`) that spawns the Blood bridge over stdio on a dynamic `127.0.0.1` port with a per-launch token (`403` without it) and cleans up the child process on exit
- **Browser fallback:** `ui/start.ps1` still runs the UI on `localhost:8723` if you want to poke at it in a browser

## Project Layout

```text
Blood-Calculator/
├── app.blood               # Top-level app orchestration
├── bridge.blood            # stdio bridge to the UI/host
├── bridge_tests.blood      # Bridge tests
├── calculator_tests.blood  # Engine & parity test suite
├── main.blood              # Entry point
├── math.blood              # Error handling & math helpers
├── package.blood           # Blood 0.0.28 manifest
├── programmer.blood        # Programmer mode logic
├── scientific.blood        # Scientific mode logic
├── standard.blood          # Standard mode logic
├── theme.blood             # 5 palettes, ANSI formatting, CSS vars
├── start.ps1               # Helper launcher script
├── host/                   # MSVC WebView2 wrapper (main.cpp, build.ps1)
└── ui/                     # Parody layout (index.html, start.ps1)
