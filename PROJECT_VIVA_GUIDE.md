# Time-Travel Debugger (TTD) Viva Guide

This guide explains how the project turns a small C-- program into saved steps that you can move through.

## 1. The Main Idea

The server runs the source program once. After each instruction, function call, and function return, it saves a **snapshot** of the call stack and variables. The client downloads those snapshots and uses their index to move forward or backward without running the program again.

```text
source.bin -> validate -> resolve calls -> execute and save snapshots
            -> write session.tdbg -> client saves ttdb_last.tdbg
```

The load balancer only carries data between the client and server. It starts the server if it is not already running.

### What is in a snapshot?

- **Call stack:** which functions are currently active.
- **Frame:** one active function, its arguments, return position, and local variables.
- **Timeline:** all snapshots in execution order.
- **Index:** a list of file offsets, one per snapshot. The client seeks to an offset to show a step.

### File formats in brief

- Upload: source bytes followed by a 4-byte checksum.
- Reply: 1-byte status, file or error text, then a 4-byte checksum.
- The checksum is a simple sum of bytes, not encryption.
- A version-2 `.tdbg` file contains a packed header, variable-length snapshots, and a snapshot-offset index.

## 2. File-by-File Guide

### `source.bin` — the program being debugged

Current example:

```text
func main
set n 48
add n 12
sub n 6
mul n 2
div n 3
func_end
```

**Process:** the server reads this program, starts at `main`, updates `n`, and saves one snapshot after each operation. The values are `48`, `60`, `54`, `108`, and `36`. The final `func_end` saves an empty-stack snapshot, so the file produces six steps.

### `helper.h` — shared data and checksum tools

The client and load balancer include this header.

**Important constants**

- `MAX_VARS_PER_FRAME` = 16 variables or arguments per frame.
- `MAX_STACK_DEPTH` = 64 active frames.
- `MAX_FUNCS` = 128 functions; `MAX_PATCHES` = 512 call patches.
- `MAX_SOURCE_BYTES` = 15 MiB; `IO_BUFFER_SIZE` = 64 KiB.
- `SOCKET_TIMEOUT_SEC` and `QUEUE_TIMEOUT_SEC` are declared but are not currently applied.

**Data structures**

- `Variable`: a name and integer value.
- `Frame`: one function's name, arguments, return location, and locals.
- `Snapshot`: a copy of the active call stack.
- `FuncEntry` and `PendingPatch`: help the server locate functions and fill in call targets.
- `TTDBHeader`: the packed header used at the start of a `.tdbg` file.
- `TrailerChecker`: keeps the last four response bytes aside as the checksum trailer.

**Functions**

- `addChecksum(sum, data, size)`: adds bytes to the running 32-bit checksum.
- `TrailerChecker::reset()`: clears its previous checksum state.
- `TrailerChecker::feed(data, size, payload)`: separates payload bytes from the last four bytes.
- `TrailerChecker::verify()`: compares the calculated checksum with the little-endian trailer.

### `server.cpp` — interpreter and snapshot creator

**Overall process:** receive source -> check its structure -> resolve function calls -> execute instructions -> save snapshots -> write `session.tdbg` -> reply to the client.

#### Stack and timeline

- `Stack()`: starts with no active function frames.
- `Stack::push(value)`: puts a function frame on top, unless the depth limit is reached.
- `Stack::pop()`: removes and returns the current function frame. It assumes the stack is not empty.
- `Stack::peek()`: returns the current frame so instructions can update its variables. It assumes the stack is not empty.
- `Stack::isEmpty()` / `Stack::depth()`: report whether frames exist and how many.
- `Stack::snapshot_into(out, maxLen)`: copies active frames, top first, into a snapshot.
- `Timeline()`: starts an empty snapshot list.
- `Timeline::record(snapshot)`: appends one snapshot and increases the step count.
- `Timeline::begin()` / `Timeline::getStepCount()`: let the writer read the first snapshot and total number of steps.

#### Read and prepare the source

- `writeHeader(file, header)`: writes the `.tdbg` header fields in order.
- `readSourceLine(input, out)`: skips blank lines and returns the next source line.
- `firstWord(line)` / `secondWord(line)`: get the first and second words, such as `func` and `main`.
- `validateProgram(path)`: checks that `func` and `func_end` blocks match and are not nested. It does not check every instruction or guarantee that `main` exists.
- `writeResolveRecord(file, offset, text)`: stores one source line in `resolve.bin`.
- `readResolveRecord(file, text)`: reads one stored line and its offset.
- `resolveProgram(source, resolve)`: copies nonblank lines to `resolve.bin`, records function locations, patches `call` targets, and returns the location of `main`.

#### Execute and save steps

- `tokenizeLine(line, tokens, max)`: splits an instruction into words such as `add`, `n`, and `12`.
- `buildSnapshot(stack)`: copies the current call stack into a new snapshot.
- `readVal(frame, text)`: reads an integer literal or finds a local variable; an unknown name becomes `0`.
- `executeProgram(resolve, mainOffset, timeline)`: executes `main`. Arithmetic instructions update locals; `call` pushes a frame; `func_end` pops a frame. It records snapshots after operations, calls, and returns. Division by zero leaves the value unchanged.
- `writeTdbg(timeline, path)`: writes the version-2 header, every variable-length snapshot, and the index of snapshot offsets. The client must read these fields in the same order.

#### Server communication

- `addChecksum(sum, data, size)`: server copy of the byte-sum calculation.
- `sendAll(socket, data, size)`: keeps sending until all bytes are sent; `MSG_NOSIGNAL` avoids a `SIGPIPE` crash.
- `recvSource(socket)`: reads the upload, checks its final four checksum bytes, and saves only the source to `source.bin`.
- `sendError(socket, message)`: sends an error status, message, and checksum.
- `sendFile(socket, path)`: sends a success status, the `.tdbg` bytes, and checksum.
- `main(argc, argv)`: listens on port `5001` by default, handles requests one at a time, and keeps serving until stopped.

**Example trace:** `set n 48` saves step 1. `add n 12` saves step 2 with `n=60`. `sub n 6` saves step 3 with `n=54`. The client later displays these stored values; it does not execute the instructions again.

### `client.cpp` — command prompt and local time travel

**Overall process:** send a source file on `start`, verify and save the returned `.tdbg`, then use its index to display snapshots locally.

#### Send and receive the file

- `recvAll(socket, buffer, size)`: waits until the requested number of bytes arrives.
- `sendAll(socket, buffer, size)`: sends all bytes, including when the OS accepts only part at a time.
- `connectToHost(host, port)`: connects to the load balancer.
- `uploadSource(socket, path)`: reads the source, calculates its checksum, sends both, then marks the upload complete.
- `receiveResponse(socket, path, error)`: checks response status and checksum; saves successful payload bytes to `ttdb_last.tdbg`.
- `requestDebugFile(source, output, error)`: connects, uploads, receives, and closes the connection.

#### Read snapshots

- `openTdbg(path, reader)`: checks the header and loads the snapshot-offset index.
- `closeTdbg(reader)`: closes the file and clears the index.
- `readBounded(file, value, size, end)`: prevents a snapshot read from going past the start of the index.
- `readString(file, value, end)`: reads a length followed by that many string bytes.
- `readSnapshotAt(reader, step)`: uses the index to find and parse one snapshot. It reads fields individually because strings make snapshots variable length; it does not read `sizeof(Snapshot)` bytes.

#### Manage and move through a session

- `initSession(session)`: starts with no file open and no active debug session.
- `closeSession(session)`: closes an active file and resets the step.
- `showCurrent(session)`: reads and prints the selected local snapshot.
- `moveBy(session, delta)`: changes the step and clamps it to the first or last snapshot.
- `cmdStart(session, source)`: downloads and opens a new trace, then selects step 1. If the new trace fails to open, the previous session remains active.
- `cmdNext()` / `cmdPrv()`: move one step.
- `cmdJmpNext(n)` / `cmdJmpPrv(n)`: move several steps.
- `printSnapshot(step, total, snapshot)`: prints the step number, call stack, arguments, and locals.
- `printHelp()`: prints available commands.
- `runCommand(session, line, quit)`: recognizes `start`, `next`, `prv`, `jmp`, `help`, `quit`, and `exit`. It also accepts a leading `ttdb`. Jump counts must be positive decimal numbers.
- `main(argc, argv)`: sets the optional load-balancer address, prints the prompt, reads commands, and closes the session on quit or input end.

**Key idea:** `next`, `prv`, and `jmp` read the local `.tdbg` file. They do not send another request to the server.

### `load_balancer.cpp` — request delivery

**Overall process:** accept clients, queue them, start the server if needed, and relay each upload and reply. It does not interpret the C-- program.

- `Queue()`: makes an empty linked queue.
- `Queue::~Queue()`: removes queue nodes when the queue is destroyed.
- `Queue::enqueue(value)`: adds a client to the back.
- `Queue::dequeue()`: removes the next client from the front.
- `Queue::isEmpty()` / `Queue::size()`: report queue state.
- `sendAll(socket, data, size)`: sends all response bytes.
- `sendError(socket, message)`: returns an error when the backend is unavailable or the waiting queue is full.
- `createListenSocket(port)`: opens the LB listener and uses `SO_REUSEADDR` to make restarts easier.
- `connectToServer(host, port)`: tries to connect to the backend.
- `startServer(port)`: starts `./server <port>` when it is not already running.
- `connectToServerWithWakeup()`: connects to the backend or starts it and retries.
- `relayOneClient(client)`: forwards the upload, then forwards the server's response.
- `acceptLoop(listener)`: accepts clients and queues them. `accept4(..., SOCK_CLOEXEC)` prevents the server child from inheriting the first client's connection during cold start.
- `dispatcherLoop()`: takes queued clients one at a time and relays them.
- `handler(signal)`: sets the stop flag when the LB receives Ctrl+C.
- `main(argc, argv)`: reads optional backend host/port and LB port, starts the accept loop, and runs the dispatcher.

**Simple networking notes:** default ports are `5001` for the server and `5000` for the LB. `SO_REUSEADDR` helps rebind a closed listener; it cannot take a port from another active process. `MSG_NOSIGNAL` prevents a failed send from terminating the program.

### Generated and reference files

| File | What it is |
|---|---|
| `ttdb_last.tdbg` | The latest successful trace downloaded by the client. The client steps through this file. |
| `session.tdbg` | The server's generated trace before it sends the trace to the client. |
| `resolve.bin` | Temporary server data containing source lines and resolved call locations. |
| `client`, `server`, `load_balancer` | Compiled programs; rebuild them after changing their `.cpp` files. |
| `Time-Travel Debugger 2.0.pdf` | Project reference material; it is not needed to run the programs. |
| `.gitignore` | Empty in the current project. |
| `.git/` | Git's project history and settings; not part of program execution. |

## 3. Build and Run

Run these commands from the project directory:

```bash
cd "/mnt/c/Users/affan/Desktop/DSA Project 1/DSA_Project_1"
g++ -std=c++17 -Wall -Wextra -pthread server.cpp -o server
g++ -std=c++17 -Wall -Wextra -pthread load_balancer.cpp -o load_balancer
g++ -std=c++17 -Wall -Wextra -pthread client.cpp -o client
```

Start the load balancer in **Terminal 1**:

```bash
./load_balancer 127.0.0.1 5001 5000
```

The LB starts the server on the first request if it is stopped. Then start the client in **Terminal 2**:

```bash
./client 127.0.0.1 5000
```

Enter:

```text
next
start source.bin
next
prv
jmp next 2
jmp prv 1
help
quit
```

Expected key steps:

```text
ttdb> no active session; run start <file> first
ttdb> Step 1 / 6 (depth=1)
  [0] main (ret=-1) locals: n=48
ttdb> Step 2 / 6 (depth=1)
  [0] main (ret=-1) locals: n=60
ttdb> Step 1 / 6 (depth=1)
  [0] main (ret=-1) locals: n=48
ttdb> Step 3 / 6 (depth=1)
  [0] main (ret=-1) locals: n=54
ttdb> Step 2 / 6 (depth=1)
  [0] main (ret=-1) locals: n=60
```

`help` shows the command list. `quit` returns to the shell.

## 4. Viva Questions and Quick Fixes

| Question or symptom | Simple answer |
|---|---|
| How does time travel work? | The server saves a snapshot after each executed operation. The client uses the file index to display an earlier or later saved snapshot. |
| Does `next` run the server again? | No. It reads the next snapshot from `ttdb_last.tdbg`. |
| What does `func_end` do? | It removes the current function frame. Returning from `main` produces the final empty-stack snapshot. |
| `failed to upload source file` | Check that the file exists and is readable from the client's current directory. Use `test -r source.bin`. |
| Freeze at `start source.bin` on first request | Rebuild and restart the load balancer so it uses `accept4(..., SOCK_CLOEXEC)`. The flag stops the auto-started server from keeping the first client connection open. |
| `checksum mismatch` | The upload or reply was changed/truncated, or the programs use mismatched versions. Rebuild all three programs and retry. |
| `damaged .tdbg file` | The downloaded file is incomplete or has an unsupported header. Rebuild all programs together and run `start source.bin` again. |
| `server busy` | The LB already has eight waiting clients. Let requests finish and retry. |
| `bind: Address already in use` | Another process owns the port. Check with `ss -ltnp`; stop only the old project process. |
| Why use a mutex in the LB? | The accept loop adds clients while the dispatcher removes them. The mutex protects the shared queue. |
| Why is the index useful? | It lets the client seek straight to a snapshot instead of replaying the program. |
| Is the checksum encryption? | No. It is only a simple sum to catch accidental transfer errors. |

### One-minute viva summary

“The server executes the source once and saves the call stack and variables as snapshots. It writes those snapshots to a `.tdbg` file and adds an index of their offsets. The client downloads the file, checks it, and uses the index for local next, previous, and jump commands. The load balancer only transfers requests and starts the server when needed.”
