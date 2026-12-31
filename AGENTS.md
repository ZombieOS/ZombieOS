# Working on ZombieOS

Read [.codex/HANDOFF.md](.codex/HANDOFF.md) when starting or resuming work. Keep it current when a change affects the build command, the current image, or verified behavior.

Implement kernel behavior in the freestanding Z# dialect. Write store apps such as NotesOS in ordinary Z# under `Packages/` and build them as standalone packages. Follow the existing native bindings for operations that need them. Keep idle RAM use low, preserve the split between the core ISO and optional apps, and measure changes with the same VM configuration.
