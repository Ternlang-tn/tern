# Tern for VS Code

Syntax highlighting, indentation and comment rules for Tern (`.tn` files), and a client for
the Tern language server (`tern lsp`).

## Install locally

Either build a `.vsix` and install it:

```sh
cd editor/vscode
npm install                      # vscode-languageclient (and vsce, to package)
npx vsce package                 # writes tern-lang-0.1.0.vsix
code --install-extension tern-lang-0.1.0.vsix
```

or link the folder into your extensions directory and reload VS Code:

```sh
cd editor/vscode && npm install
ln -s "$PWD" ~/.vscode/extensions/tern-lang
```

Highlighting works without `npm install`; the language server needs `vscode-languageclient`.

## Language server

The extension runs `tern lsp` over stdio, so `tern` must be on your `PATH` (run
`./install.sh` at the repo root). It provides:

- errors and hints as you type (from `tern check`);
- **Format Document** (the same layout as `tern fmt`); format on save is off by default,
  turn it on with `"[tern]": {"editor.formatOnSave": true}`;
- go to definition and hover for functions, structs, and enums, in the file and in the
  modules it imports (including the standard library);
- signature help inside calls, completion (after `module.`: that module's functions; elsewhere
  this file's names, imported modules, keywords, and builtins);
- the outline (document symbols: structs with their fields, enums with their variants,
  functions with their nested functions) and **Go to Symbol in Workspace**.

Names are matched as text (no local variables, fields after `x.`, or shadowing yet).

Settings:

- `tern.path`: the `tern` command to run (default `tern`)
- `tern.lsp.enabled`: set to `false` to use only highlighting (default `true`)

**Tern: Restart Language Server** restarts it (it also restarts when these settings change,
e.g. after rebuilding `tern`).
