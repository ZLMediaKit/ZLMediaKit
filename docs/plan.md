# Have the plan reviewed before you start

Do not start writing tests or code until the plan has passed an independent review. The test or small program used in step 1 to reproduce the problem is the exception. A new feature also needs its plan reviewed first.

## What the plan says

Keep it within one page. Do not commit it to the repository.

- How the problem is triggered, and which component holds the root cause. For a new feature, what problem it solves.
- What you change, and why you change it there.
- Which callers and protocols are affected, and how they will change.
- What it costs, whether there is a simpler way, and why you do not use it.
- Which cases to test: normal and abnormal live streams, and start, stop, disconnect and reconnect.
- If it changes code that runs for every packet or every frame, measure the numbers before the change first, and state what result counts as passing.

## Review the plan

Find a reviewer as described in "Who reviews" in [review.md](review.md), and give it only the code and the plan. The reviewer answers each question, with evidence:

1. Work out the trigger yourself. Is the root cause right?
2. Does it change the component that causes the problem, or only keep the symptom from showing?
3. Which callers, protocols or abnormal cases are missing?
4. Will it bring in new thread, memory or performance problems?
5. Is there a simpler way, or an existing implementation that can be used directly?
6. Can the listed tests prove that the problem is fixed and nothing else is broken?

If there is a must-fix problem, change the plan first and have it reviewed again, until it passes. The reviewer may use a small program to check a doubt.

If the change is large, or involves trade-offs, the user makes the decision after it passes review.

## When you may skip this review

All three must hold: a few lines finish the change, the root cause is clear, and no other caller is affected. You still have to write down the root cause and the fix first, and the independent review after writing the code cannot be skipped either. When in doubt, send it for review.

## When the plan has to change

If you find while writing code that the plan is wrong, stop, change the plan and have it reviewed again; do not keep patching the code.
