<!-- SPDX-License-Identifier: Apache-2.0 -->

# CLI control migration

A session now checks who acquired control. Reusing a display name or seeing
`held: true` in `control.get` no longer authorizes a write or release.
A GUI write requires control. A headless session reports `held: false` when idle
and admits a single write without acquisition. Acquire before a sequence that must
exclude other writers.

## One connection

Start `alcedo-cli --session NAME batch` and keep its standard input open. Send one
JSON object per line. Read the line with the same ID before sending the next command.
Use a single process for acquisition, edits, task waits and release.

```jsonl
{"id":1,"method":"control.acquire","params":{"holder_name":"photo-tools"}}
{"id":2,"method":"editor.set","params":{"field":"exposure","value":0.5}}
{"id":3,"method":"control.release"}
```

Batch ignores `ALTRAW_CONTROL`. The server binds control to the connection and returns
no credential. Closing the connection revokes that writer. Stop on the first error.
Batch reads more lines after an error, so do not prequeue dependent operations.

## Separate CLI processes

Capture the private `credential` field from a successful `call control.acquire` and
pass it via `ALTRAW_CONTROL` to subsequent calls for that session. Keep the acquisition
output out of logs. Never put the credential in command arguments, notes or project files.
For example, with an open editor and PowerShell 7, in a shell dedicated to one client,

```powershell
$session = 'gui'
$acquired = alcedo-cli --session $session --json call control.acquire | ConvertFrom-Json
if ($LASTEXITCODE -or !$acquired.credential) { throw 'Control was refused' }
$env:ALTRAW_CONTROL = $acquired.credential
try {
    alcedo-cli --session $session --json call editor.set '{"field":"exposure","value":0.5}'
    if ($LASTEXITCODE) { throw 'Edit failed' }
} finally {
    alcedo-cli --session $session --json call control.release
    Remove-Item Env:ALTRAW_CONTROL
    Remove-Variable acquired
}
```

A short CLI exit keeps the acquisition. Release it explicitly or use Stop in the
task list. A new acquisition issues a new credential. Keep the environment private
because subprocesses can inherit it.

## Waiting and errors

- `export.run` returns a task ID. Wait with `tasks.wait` and check the final
  `state` and `message` before editing or releasing. Control stays busy through
  all files and any required editor restoration. A restore failure can leave valid
  committed files. Check the counts and `export.status`.
- `-32003` means control is missing. `-32005` means another writer or operation
  is active. Reads such as `control.get` and `tasks.list` remain available.
- On `-32004` the user stopped the operation. Ask the user before acquiring again.
  A timeout (`-32006`) or lost reply can leave completed edits. Inspect state before
  continuing. Never retry a write automatically.
- A headless connection that lost control through Stop or a write timeout must
  acquire again to write. This applies after the pending operation finishes and
  after another writer releases control. Reads remain available.
- Keep the connection open if you need to cancel an implicit headless export.
  Only its initiating connection can cancel it. For separate CLI calls, acquire
  before starting the export and pass the credential to the cancellation call.
