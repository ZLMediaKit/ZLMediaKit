# ZLMediaKit: rules for AI coding tools

You are changing a C++11 streaming media server and SDK. It runs unattended on public networks, and one process serves many streams at once: one out-of-bounds access, or one access on the wrong thread, can interrupt all of them together.

## Core rules

Always follow these.

**How to change code**

1. **Fix the root cause. Do not patch the symptom.** Write down how the problem is triggered, which component holds the root cause and why you fix it there, then change the code. If you cannot write this down, do not change anything; tell the user you are not sure yet. Making the error disappear with a null check, a delay, a retry, a swallowed exception or a special case is not a fix. If you have to keep adding special cases to pass, stop and look for the root cause again. If only a mitigation is possible for now, the user decides, and you must not call it fixed.
2. **One pull request fixes one root cause, and fixes it completely.** Also fix the other places with the same root cause, and the code that would break after the fix. A problem with a different root cause needs a separate pull request; tell the user first.
3. **Have the plan reviewed before you start.** State what you change, why, who is affected and how you test it. A reviewer who took no part in the design reviews it, and you write code only after it passes. You may skip this review only when a few lines finish the change, the root cause is clear and no other caller is affected.
4. **Every problem you find must be dealt with.** A problem that this change brings in must be fixed, however rare; writing it in the pull request description is not enough. "It was already there" is no reason to let it go: first check whether it has the same root cause, and whether this change makes it happen more easily.
5. **Do not affect existing features.** Find every caller first, then make the change. The API, settings and public C++ methods must keep working as before.
6. **Do not over-design.** Use existing implementations first. For every new class, parameter, state and branch, you must be able to say what problem it solves.

**Writing code**

7. **Access an object only on the `EventPoller` thread it belongs to.** Do not block that thread, and do not call callbacks while holding a lock.
8. **Memory safety.** Network packets, files and API parameters are all untrusted; check the length before you use them. Use a `weak_ptr` in a callback that runs later; do not capture `this` directly.
9. **Live streaming must not become slower.** A change to code that runs for every packet or every frame needs measurements from before and after. If it is slower, use another approach; an explanation does not make it acceptable.

**What counts as done**

10. **Every new branch and guard has a test.** When the branch or guard is taken out, a test must fail.
11. **Have evidence.** "I ran it and nothing went wrong" does not prove that threads and memory are fine; reason it through rule by rule. Say when something is inferred, and say when something is not tested.
12. **The code must also pass an independent review.** Before you push, open a pull request or update one, a reviewer who took no part in writing it reviews one specific commit, however small the change. Your own check, passing tests and bot comments cannot replace this.
13. **Ask the user before anything public.** Ask every time before you push, open a pull request, comment, merge or close, and state which commit was reviewed and what the conclusion was. If you find a suspected vulnerability, tell only the user; do not make it public.

## Steps and index

Read each step's document when you reach that step; you do not need to read them all at once. Do not go to the next step until the previous one has passed.

| Step | What to do | Read first |
| :-- | :-- | :-- |
| 1 | Find the root cause and set the scope of the change | [docs/root-cause.md](docs/root-cause.md) |
| 2 | Write a plan, give it to an independent reviewer, and start only after it passes | [docs/plan.md](docs/plan.md) |
| 3 | Write a test and confirm that it fails without your change | [docs/testing.md](docs/testing.md) |
| 4 | Change the code, run all tests and compare with before the change | [docs/coding.md](docs/coding.md) |
| 5 | Commit locally, then give it to an independent reviewer | [docs/review.md](docs/review.md) |
| 6 | After the review passes, push and open the pull request | [docs/pull-request.md](docs/pull-request.md) |

- If at any step you find that the plan is wrong, go back to step 2; if the root cause was wrong, go back to step 1. Do not keep patching the code.
- When you are the reviewer: to review a plan, read the documents of steps 1, 2 and 5; to review code, read the documents of steps 1 and 5.
- For a change to documents only, start at step 5.
- When you translate comments, settings or documents, read [.agent/skills/translation/SKILL.md](.agent/skills/translation/SKILL.md).
- To learn how the code works, see [How it works](https://docs.zlmediakit.com/reference/architecture).
