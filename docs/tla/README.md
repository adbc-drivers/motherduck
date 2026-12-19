# Browser login model

`BrowserLogin.tla` models how browser login shares a token between connection
threads and processes (`src/motherduck/auth/token_cache.cc` and
`MotherduckDatabase::Connect`):

- the per-process login mutex and the `credentials.json.lock` file lock;
- the `credentials.json.login` announcement;
- reading and saving `credentials.json`;
- failure sharing, within a process and, with `ShareAcrossProcesses`, across
  processes through `credentials.json.failure`;
- rejecting a token, removing it from the file and logging in again;
- another tool (the MotherDuck CLI) rewriting the file without the lock.

Time is abstracted away. Login outcomes are nondeterministic, and tokens expire
at any point.

Run it with TLC (`tla2tools.jar`, v1.7.4 or later):

```sh
java -cp tla2tools.jar tlc2.TLC -workers auto -config BrowserLogin_Fixed.cfg BrowserLogin.tla
```

| Config | Result |
| --- | --- |
| `BrowserLogin_Fixed.cfg` (2 processes, 2 threads each, failures shared across processes, as the driver does) | All invariants hold, no deadlock (2,248,626 states) |
| `BrowserLogin_OneProcess.cfg` (1 process, 3 threads) | All invariants hold (79,560 states) |
| `BrowserLogin_DriverOnly.cfg` (as `Fixed`, failures shared only within a process) | `NoBrowserAfterSharedFailure` fails: a process waiting for the lock while another's login fails opens a second browser. This is why the driver records `credentials.json.failure` |
| `BrowserLogin_WithCli.cfg` | `ProfilesKept` and `SavedTokenKept` fail: the CLI writes `credentials.json` without the lock, so its write and the driver's can undo each other |
