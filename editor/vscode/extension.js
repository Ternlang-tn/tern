// Starts the Tern language server (`tern lsp`, over stdio) for .tn files, and adds the
// `Tern: Restart Language Server` command. Highlighting and editing rules work without
// it; if vscode-languageclient isn't installed or `tern.lsp.enabled` is false, this
// does nothing.
const vscode = require("vscode");

let client = null;

function start() {
    const config = vscode.workspace.getConfiguration("tern");
    if (!config.get("lsp.enabled", true)) {
        return;
    }
    let lc;
    try {
        lc = require("vscode-languageclient/node");
    } catch (e) {
        return;
    }
    const command = config.get("path", "tern") || "tern";
    const server = { command, args: ["lsp"], transport: lc.TransportKind.stdio };
    client = new lc.LanguageClient(
        "tern",
        "Tern Language Server",
        { run: server, debug: server },
        { documentSelector: [{ scheme: "file", language: "tern" }] }
    );
    client.start().catch((err) => {
        vscode.window.showWarningMessage(
            `Tern: couldn't start \`${command} lsp\` (${err.message}). ` +
            "Put `tern` on your PATH or set `tern.path`."
        );
    });
}

async function restart() {
    if (client) {
        const old = client;
        client = null;
        await old.stop().catch(() => {});
    }
    start();
}

function activate(context) {
    context.subscriptions.push(vscode.commands.registerCommand("tern.restartServer", restart));
    context.subscriptions.push(vscode.workspace.onDidChangeConfiguration((e) => {
        if (e.affectsConfiguration("tern")) {
            restart();
        }
    }));
    context.subscriptions.push({ dispose: () => client && client.stop() });
    start();
}

function deactivate() {
    return client ? client.stop() : undefined;
}

module.exports = { activate, deactivate };
