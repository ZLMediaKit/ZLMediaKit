# Find the root cause and set the scope

## Before you start

- Search open issues and pull requests. If someone is already working on the same thing, tell the user, and do not redo it.
- For a new feature, an architecture change or a change across several modules, first ask the user to open an issue, and agree on the approach with the maintainers before you write it.

## Find the root cause

1. Reproduce the problem, preferably with a test or a small program. If you cannot reproduce it and can only infer it from reading the code, say that it is inferred.
2. Trace back from where it goes wrong: who wrote the wrong value, who released the object, on which thread the state was changed. Follow it to the earliest place that did something wrong.
3. Write down three things: how it is triggered, which component holds the root cause, and why you fix it there.
4. Verify: change it, and the problem disappears; change it back, and the problem reproduces. If the problem disappears but you cannot say why, you have not found it.

## What patching the symptom means

| Problem | Patching the symptom | Fixing the root cause |
| :-- | :-- | :-- |
| A TCP port is in use, and after `RtpServer` fails to start, the UDP port is never released | Force the old port closed before the next start | A callback held a reference to its own socket. Set the callback only after TCP listening succeeds (#4941) |
| A crash from accessing a released object in a callback | Add a null check before the access | Capture a `weak_ptr` in the callback, and take a strong reference when it runs |
| A test fails now and then | Make the `sleep` longer, or rerun until it passes | Find out what it is waiting for, and wait for that event |

Checking external data at the input boundary is not patching the symptom.

## Set the scope

Draw the boundary by root cause, not by line count, symptom, function or file.

**Fix together in this pull request:**

- Other errors caused by the same root cause, including other call sites and other protocols.
- Code that would break once the root cause is fixed, such as callers that depend on the old behavior.
- Problems that this change brings in, and old problems that become more likely or more serious because of this change.

**Open a separate pull request:**

- Problems with a different root cause, even in the same function. Note the trigger and the impact, and tell the user.

A problem that this change brings in must be fixed, however hard it is to trigger. If the fix is very costly, list the costs and options and let the user decide; you must not let it go by writing it up yourself as a "known limitation".

When in doubt, ask: without fixing it, is this root cause fix still complete and correct? If it is not complete, fix it together; if it is, open a separate one. "One pull request fixes one root cause" is no reason to fix only one place.

## When to stop

- You have to keep adding states and special cases to pass: the root cause or the approach is wrong. Go back to "Find the root cause", then [make a plan](plan.md) again; do not keep patching the code.
- The same change has twice failed review because of newly introduced problems: same as above.
- Only a mitigation really is possible for now: tell the user that it is a mitigation, why, and what the complete fix would be, and let the user decide. You must not call it fixed.
