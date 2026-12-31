# NotesOS

NotesOS is a plain-text editor for ZombieOS, written as a Z# window application. The store package uses the project ID `zos_notesos`. The desktop and FileOS launch the same package.

Use **File** to create, open, save or save a copy. The first save asks for a filename. **Edit** can revert to the saved text and restore a previous edit. **View** shows document statistics and toggles the status bar.

On ZombieOS, filenames use the current FileOS folder. Ctrl+N starts a new note, Ctrl+O opens a file, Ctrl+S saves, and Ctrl+Shift+S saves a copy. The status bar tracks the caret and document length.

On Windows, use the File menu for document commands. The native text field supports selection, copy, cut, paste and undo. Choose **View > Document statistics** to check the current text. When running a packaged app, Z# resolves filenames inside its extracted package folder. The default is `%LOCALAPPDATA%\ZombieOS\ZSharp\packages\zos_notesos\1.1.0.0\<package hash>\`. Each package build has its own folder. `ZSHARP_PACKAGE_CACHE` overrides the cache root. When running the source using `zsharp run Main.zsharp`, filenames use the project folder.

## Build the store file

From this directory, use Z# Generation 2 Beta 4 or the earlier 1.5.0.0 compiler. On Windows, build and launch the archive in PowerShell.

```powershell
.\tools\build-app.ps1
zsharp run .\build\NotesOS.zapp
```

Under Linux or WSL, build with Bash.

```sh
tools/build-app
```

Upload `build/NotesOS.zapp` to the ZOS Store. Set `ZOS_ZSHARP` to an absolute compiler path if `zsharp` is outside your PATH. An optional output argument selects a different destination. From the ZombieOS checkout, `tools/build-release` also emits the exact file bundled in its ISO at `build/Programs/NotesOS.zapp`.

## Source

- `Main.zsharp` defines the window, document and filename fields, and buttons.
- `Editor.zss` sets the editor's window styles.
- `Actions.zsharp` implements the document actions using Z# file and window APIs.
- `Document.settings` declares the filename field, open action and shortcuts for the ZombieOS window host.
- `project.zsettings` sets the package identity, version, dependencies and startup window.

The Gen 2 packager includes the compiled actions in its module directory. The 1.5 build supplies a separate compiled actions file for older ZombieOS images. In a sibling NotepadOS source checkout, `tools/build-notepad-iso ../ZombieOS` builds a matching desktop image with that checkout's app.
