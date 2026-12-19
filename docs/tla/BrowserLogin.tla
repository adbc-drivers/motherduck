--------------------------- MODULE BrowserLogin ---------------------------
(***************************************************************************)
(* Browser login's token sharing in src/motherduck/auth/token_cache.cc and *)
(* MotherduckDatabase::Connect, for one account (one credentials file).    *)
(*                                                                         *)
(* Procs run the driver, each with Threads making one connection attempt:  *)
(*   Connect: Get, then connect; if the endpoint rejects a saved token,    *)
(*   Reject it and Get once more.                                          *)
(*   Get: under the process mutex, use the token in memory, else the       *)
(*   file's, else Login.                                                   *)
(*   Login: under the cross-process file lock, use a token another         *)
(*   process saved meanwhile, else fail with a login of this process that  *)
(*   failed during this attempt (failure sharing), else announce and log   *)
(*   in through the browser, then save the token (read the file, rename    *)
(*   the update over it) and remove the announcement.                      *)
(*   Reject: under the mutex, if the token is still this process's and the *)
(*   API rejects it, remove it from the file (under the file lock, only if *)
(*   the file still holds it) and forget it.                               *)
(* Another tool (the MotherDuck CLI) rewrites the file without the lock,   *)
(* also by reading it and renaming an update over it.                      *)
(*                                                                         *)
(* Abstractions: no time. A login's outcome (approved, or denied/timed     *)
(* out) is a nondeterministic choice; tokens expire at any moment. Waits   *)
(* for the lock don't time out (the code waits for an announced login).    *)
(* The 60s pause after a denial isn't modeled (only failure sharing).      *)
(* ShareAcrossProcesses models credentials.json.failure: a failed login is *)
(* recorded with its time, and an attempt (in any process) that began      *)
(* before it fails with it; a successful login removes the record.         *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Procs,        \* driver processes, e.g. {"A", "B"}
    Threads,      \* connection threads per process, e.g. {1, 2}
    MaxTokens,    \* bound on tokens issued
    WithCli,      \* whether the CLI writes the file too
    ShareAcrossProcesses  \* the fix: failures are recorded in credentials.json.failure

NoToken == 0
Nobody == "none"
Tokens == 1..MaxTokens

VARIABLES
    file,         \* credentials.json: [top |-> token or NoToken, profiles |-> set of profile names]
    lock,         \* the process holding credentials.json.lock, or Nobody
    announced,    \* credentials.json.login exists
    mutex,        \* mutex[p]: the thread holding process p's login mutex, or 0
    mem,          \* mem[p]: process p's token in memory (TokenCache::token_), or NoToken
    finished,     \* finished[p]: logins process p finished (Attempt::logins)
    failed,       \* failed[p]: the number of p's latest failed login, 0 if none
    valid,        \* tokens the server accepts
    issued,       \* tokens issued so far
    pc,           \* pc[p][t]: where thread t of process p is
    since,        \* since[p][t]: finished[p] when the attempt began
    cred,         \* cred[p][t]: the token the thread connects with
    fresh,        \* fresh[p][t]: cred comes from a login just now
    retried,      \* retried[p][t]: the thread already rejected a token and retried
    snap,         \* snap[p][t]: the file as read before a save
    cliPc,        \* the CLI: "idle", "wrote" (read, about to write) or "done"
    cliSnap,      \* the file as the CLI read it
    browsers,     \* ghost: browser logins started
    doomed,       \* ghost: doomed[p][t] = a login failed while the thread waited for it
    cliProfiles,  \* ghost: profiles the CLI has written
    lastSaved,    \* ghost: the token a driver saved last, or NoToken
    clock,        \* wall-clock time, abstracted: it advances when a login fails
    failRec,      \* credentials.json.failure: when the latest login failed, 0 if none
    started       \* started[p][t]: the clock when the thread's attempt began

vars == <<file, lock, announced, mutex, mem, finished, failed, valid, issued, pc,
          since, cred, fresh, retried, snap, cliPc, cliSnap, browsers, doomed,
          cliProfiles, lastSaved, clock, failRec, started>>

Waiting == {"acqMutex", "acqLock", "rejectMutex", "forgetLock"}

Init ==
    /\ file \in [top: {NoToken, 1}, profiles: {{}}]
    /\ lock = Nobody
    /\ announced = FALSE
    /\ mutex = [p \in Procs |-> 0]
    /\ mem = [p \in Procs |-> NoToken]
    /\ finished = [p \in Procs |-> 0]
    /\ failed = [p \in Procs |-> 0]
    /\ valid \in SUBSET {1}            \* a saved token, valid or already expired
    /\ issued = 1
    /\ pc = [p \in Procs |-> [t \in Threads |-> "start"]]
    /\ since = [p \in Procs |-> [t \in Threads |-> 0]]
    /\ cred = [p \in Procs |-> [t \in Threads |-> NoToken]]
    /\ fresh = [p \in Procs |-> [t \in Threads |-> FALSE]]
    /\ retried = [p \in Procs |-> [t \in Threads |-> FALSE]]
    /\ snap = [p \in Procs |-> [t \in Threads |-> file]]
    /\ cliPc = IF WithCli THEN "idle" ELSE "done"
    /\ cliSnap = file
    /\ browsers = 0
    /\ doomed = [p \in Procs |-> [t \in Threads |-> FALSE]]
    /\ cliProfiles = {}
    /\ lastSaved = NoToken
    /\ clock = 1
    /\ failRec = 0
    /\ started = [p \in Procs |-> [t \in Threads |-> 0]]

Goto(p, t, l) == pc' = [pc EXCEPT ![p][t] = l]

\* Connect: the attempt begins.
Start(p, t) ==
    /\ pc[p][t] = "start"
    /\ since' = [since EXCEPT ![p][t] = finished[p]]
    /\ started' = [started EXCEPT ![p][t] = clock]
    /\ Goto(p, t, "acqMutex")
    /\ UNCHANGED <<file, lock, announced, mutex, mem, finished, failed, valid, issued,
                   cred, fresh, retried, snap, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec>>

\* Get: take the process mutex.
AcqMutex(p, t) ==
    /\ pc[p][t] = "acqMutex"
    /\ mutex[p] = 0
    /\ mutex' = [mutex EXCEPT ![p] = t]
    /\ Goto(p, t, "get")
    /\ UNCHANGED <<file, lock, announced, mem, finished, failed, valid, issued, since,
                   cred, fresh, retried, snap, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

Release(p) == mutex' = [mutex EXCEPT ![p] = 0]

\* Get: the token in memory, else the file's (read without the lock), else Login.
Get(p, t) ==
    /\ pc[p][t] = "get"
    /\ \/ /\ mem[p] # NoToken
          /\ cred' = [cred EXCEPT ![p][t] = mem[p]]
          /\ fresh' = [fresh EXCEPT ![p][t] = FALSE]
          /\ Release(p)
          /\ Goto(p, t, "connect")
          /\ UNCHANGED mem
       \/ /\ mem[p] = NoToken
          /\ file.top # NoToken
          /\ mem' = [mem EXCEPT ![p] = file.top]
          /\ cred' = [cred EXCEPT ![p][t] = file.top]
          /\ fresh' = [fresh EXCEPT ![p][t] = FALSE]
          /\ Release(p)
          /\ Goto(p, t, "connect")
       \/ /\ mem[p] = NoToken
          /\ file.top = NoToken
          /\ Goto(p, t, "acqLock")
          /\ UNCHANGED <<mutex, mem, cred, fresh>>
    /\ UNCHANGED <<file, lock, announced, finished, failed, valid, issued, since, retried,
                   snap, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

\* Login: take the file lock (waiting for another process's login).
AcqLock(p, t) ==
    /\ pc[p][t] = "acqLock"
    /\ lock = Nobody
    /\ lock' = p
    /\ announced' = FALSE              \* a leftover announcement is removed
    /\ Goto(p, t, "checkFile")
    /\ UNCHANGED <<file, mutex, mem, finished, failed, valid, issued, since, cred, fresh,
                   retried, snap, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

\* A login that failed during the thread's attempt: one of this process
\* (failure sharing in the process), or, with the fix, of any process.
SharedFailure(p, t) ==
    \/ failed[p] > since[p][t]
    \/ ShareAcrossProcesses /\ failRec > started[p][t]

\* Login, holding both: another's token, a shared failure, or a browser login.
CheckFile(p, t) ==
    /\ pc[p][t] = "checkFile"
    /\ \/ /\ file.top # NoToken        \* (rejected tokens were removed already)
          /\ mem' = [mem EXCEPT ![p] = file.top]
          /\ cred' = [cred EXCEPT ![p][t] = file.top]
          /\ fresh' = [fresh EXCEPT ![p][t] = FALSE]
          /\ lock' = Nobody
          /\ Release(p)
          /\ Goto(p, t, "connect")
          /\ UNCHANGED <<announced, browsers>>
       \/ /\ file.top = NoToken
          /\ SharedFailure(p, t)
          /\ lock' = Nobody
          /\ Release(p)
          /\ Goto(p, t, "failed")
          /\ UNCHANGED <<mem, cred, fresh, announced, browsers>>
       \/ /\ file.top = NoToken
          /\ ~SharedFailure(p, t)
          /\ announced' = TRUE
          /\ browsers' = browsers + 1
          /\ Goto(p, t, "login")
          /\ UNCHANGED <<mem, cred, fresh, lock, mutex>>
    /\ UNCHANGED <<file, finished, failed, valid, issued, since, retried, snap, cliPc,
                   cliSnap, doomed, cliProfiles, lastSaved, clock, failRec, started>>

\* The browser login ends: approved (a new token), or denied or timed out.
LoginEnds(p, t) ==
    /\ pc[p][t] = "login"
    /\ finished' = [finished EXCEPT ![p] = finished[p] + 1]
    /\ \/ /\ issued < MaxTokens
          /\ issued' = issued + 1
          /\ valid' = valid \cup {issued + 1}
          /\ mem' = [mem EXCEPT ![p] = issued + 1]
          /\ cred' = [cred EXCEPT ![p][t] = issued + 1]
          /\ fresh' = [fresh EXCEPT ![p][t] = TRUE]
          /\ Goto(p, t, "saveRead")
          \* A login succeeded: the failure no longer stands (the code erases it),
          \* and a later login is for a new reason.
          /\ failed' = [failed EXCEPT ![p] = 0]
          /\ doomed' = [q \in Procs |-> [u \in Threads |-> FALSE]]
          /\ UNCHANGED <<lock, mutex, announced, clock, failRec>>
       \/ /\ failed' = [failed EXCEPT ![p] = finished[p] + 1]
          /\ clock' = clock + 1
          /\ failRec' = IF ShareAcrossProcesses THEN clock + 1 ELSE failRec
          /\ announced' = FALSE
          /\ lock' = Nobody
          /\ Release(p)
          /\ Goto(p, t, "failed")
          \* Every thread blocked on this login has had its answer: in this process,
          \* those waiting for the mutex it held; in any process, those waiting
          \* for the file lock it held.
          /\ doomed' = [q \in Procs |-> [u \in Threads |->
                           \/ doomed[q][u]
                           \/ (q = p /\ u # t /\ pc[q][u] \in Waiting)
                           \/ pc[q][u] \in {"acqLock", "forgetLock"}]]
          /\ UNCHANGED <<issued, valid, mem, cred, fresh>>
    /\ UNCHANGED <<file, since, retried, snap, cliPc, cliSnap, browsers, cliProfiles, lastSaved, started>>

\* SaveToken: read the file, then rename the update over it.
SaveRead(p, t) ==
    /\ pc[p][t] = "saveRead"
    /\ snap' = [snap EXCEPT ![p][t] = file]
    /\ Goto(p, t, "saveWrite")
    /\ UNCHANGED <<file, lock, announced, mutex, mem, finished, failed, valid, issued,
                   since, cred, fresh, retried, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

SaveWrite(p, t) ==
    /\ pc[p][t] = "saveWrite"
    /\ file' = [snap[p][t] EXCEPT !.top = mem[p]]
    /\ lastSaved' = mem[p]
    /\ failRec' = IF ShareAcrossProcesses THEN 0 ELSE failRec   \* a login succeeded
    /\ announced' = FALSE              \* only after saving
    /\ lock' = Nobody
    /\ Release(p)
    /\ Goto(p, t, "connect")
    /\ UNCHANGED <<mem, finished, failed, valid, issued, since, cred, fresh, retried,
                   snap, cliPc, cliSnap, browsers, doomed, cliProfiles, clock, started>>

\* Connect to the endpoint with cred.
ConnectStep(p, t) ==
    /\ pc[p][t] = "connect"
    /\ IF cred[p][t] \in valid THEN Goto(p, t, "ok")
       ELSE IF fresh[p][t] \/ retried[p][t] THEN Goto(p, t, "failed")
       ELSE Goto(p, t, "rejectMutex")
    /\ UNCHANGED <<file, lock, announced, mutex, mem, finished, failed, valid, issued,
                   since, cred, fresh, retried, snap, cliPc, cliSnap, browsers, doomed,
                   cliProfiles, lastSaved, clock, failRec, started>>

\* Reject: take the mutex; a token another thread replaced means retry Get.
RejectMutex(p, t) ==
    /\ pc[p][t] = "rejectMutex"
    /\ mutex[p] = 0
    /\ retried' = [retried EXCEPT ![p][t] = TRUE]
    /\ IF cred[p][t] # mem[p]
       THEN /\ Goto(p, t, "acqMutex")
            /\ UNCHANGED mutex
       ELSE /\ mutex' = [mutex EXCEPT ![p] = t]
            /\ Goto(p, t, IF cred[p][t] \in valid THEN "keep" ELSE "forgetLock")
    /\ UNCHANGED <<file, lock, announced, mem, finished, failed, valid, issued, since,
                   cred, fresh, snap, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

\* The API accepts the token: the failure had another cause; give up.
Keep(p, t) ==
    /\ pc[p][t] = "keep"
    /\ Release(p)
    /\ Goto(p, t, "failed")
    /\ UNCHANGED <<file, lock, announced, mem, finished, failed, valid, issued, since,
                   cred, fresh, retried, snap, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

\* ForgetLocked: under the file lock, remove the token if the file still holds it.
ForgetLock(p, t) ==
    /\ pc[p][t] = "forgetLock"
    /\ lock = Nobody
    /\ lock' = p
    /\ Goto(p, t, "forget")
    /\ UNCHANGED <<file, announced, mutex, mem, finished, failed, valid, issued, since,
                   cred, fresh, retried, snap, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

Forget(p, t) ==
    /\ pc[p][t] = "forget"
    /\ file' = IF file.top = cred[p][t] THEN [file EXCEPT !.top = NoToken] ELSE file
    /\ mem' = [mem EXCEPT ![p] = NoToken]
    /\ lock' = Nobody
    /\ Release(p)
    /\ Goto(p, t, "acqMutex")          \* Connect calls Get once more
    /\ UNCHANGED <<announced, finished, failed, valid, issued, since, cred, fresh, retried,
                   snap, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

\* The server stops accepting a token (it expired or was revoked).
Expire ==
    /\ \E k \in valid : valid' = valid \ {k}
    /\ UNCHANGED <<file, lock, announced, mutex, mem, finished, failed, issued, pc, since,
                   cred, fresh, retried, snap, cliPc, cliSnap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

\* The CLI saves its profiles: it reads the file, then renames an update over
\* it, without the lock. The update adds a profile and keeps the top token.
CliRead ==
    /\ cliPc = "idle"
    /\ cliSnap' = file
    /\ cliPc' = "wrote"
    /\ UNCHANGED <<file, lock, announced, mutex, mem, finished, failed, valid, issued, pc,
                   since, cred, fresh, retried, snap, browsers, doomed, cliProfiles, lastSaved, clock, failRec, started>>

CliWrite ==
    /\ cliPc = "wrote"
    /\ file' = [cliSnap EXCEPT !.profiles = @ \cup {"cli"}]
    /\ cliProfiles' = cliProfiles \cup {"cli"}
    /\ cliPc' = "done"
    /\ UNCHANGED <<lock, announced, mutex, mem, finished, failed, valid, issued, pc, since,
                   cred, fresh, retried, snap, cliSnap, browsers, doomed, lastSaved, clock, failRec, started>>

Done == \A p \in Procs, t \in Threads : pc[p][t] \in {"ok", "failed"}

Next ==
    \/ \E p \in Procs, t \in Threads :
          \/ Start(p, t) \/ AcqMutex(p, t) \/ Get(p, t) \/ AcqLock(p, t)
          \/ CheckFile(p, t) \/ LoginEnds(p, t) \/ SaveRead(p, t) \/ SaveWrite(p, t)
          \/ ConnectStep(p, t) \/ RejectMutex(p, t) \/ Keep(p, t)
          \/ ForgetLock(p, t) \/ Forget(p, t)
    \/ Expire
    \/ CliRead \/ CliWrite
    \/ (Done /\ cliPc = "done" /\ UNCHANGED vars)

Spec == Init /\ [][Next]_vars

----------------------------------------------------------------------------
(* Properties *)

TypeOK ==
    /\ lock \in Procs \cup {Nobody}
    /\ file.top \in {NoToken} \cup Tokens
    /\ \A p \in Procs : mutex[p] \in {0} \cup Threads

\* At most one browser login at a time, across processes.
OneLoginAtATime ==
    Cardinality({<<p, t>> \in Procs \X Threads : pc[p][t] = "login"}) <= 1

\* A thread holding the file lock also holds its process's mutex.
LockUnderMutex ==
    \A p \in Procs, t \in Threads :
        pc[p][t] \in {"checkFile", "login", "saveRead", "saveWrite", "forget"} =>
            /\ mutex[p] = t
            /\ lock = p

\* A thread that waited for a login that failed doesn't open the browser again
\* in the same attempt.
NoBrowserAfterSharedFailure ==
    \A p \in Procs, t \in Threads : pc[p][t] = "login" => ~doomed[p][t]

\* The driver never loses a profile another tool wrote to the file.
ProfilesKept == cliPc = "done" => cliProfiles \subseteq file.profiles

\* A token a driver saved stays in the file while the server still accepts it,
\* unless a newer one replaced it.
SavedTokenKept == lastSaved \in valid => file.top # NoToken

=============================================================================
