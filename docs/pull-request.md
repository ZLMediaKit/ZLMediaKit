# Commit and open a pull request

## Before you commit

- Confirm the files to commit one by one; do not use `git add .`. Do not commit build output, AI plans and reports, local settings, passwords, or addresses of customers.
- Write commit messages and pull request titles in English: `fix(rtp): release the ports if RtpServer fails to start`.
- Types: `fix`, `feat`, `perf`, `refactor`, `docs`, `test`, `ci`.
- For a problem in a submodule, open the pull request in its own repository. Do not change submodule content here, and do not update its version along the way.

## Write the description

- Fill in every item of the pull request template, in Chinese or English, and keep it within one page.
- A bug fix must state: the root cause, under what conditions it happens, and whether the default configuration runs into it.
- Write only what you tested. Say when something is inferred, and say when something could not be tested.
- If you changed the API, settings or public C++ methods, state what changed and what users must do.
- State which parts AI wrote, and the source and license of copied code. Do not use code whose source cannot be found. Code under the GPL or another license that conflicts with MIT cannot be merged, even if rewritten.
- If there is a merge order with other pull requests, write it at the start of the description.

## Push and open a pull request

- The commit to be pushed must already have passed the [independent review](review.md). When you ask the user for approval, state the reviewed commit hash and the conclusion.
- If the work is not finished, open it as a draft; do not open a ready pull request and then comment that it should not be merged yet.
- When the fix for one root cause is too large and has to be split into several pull requests, each one must be correct when merged alone, and you must state the order and what is still missing. If that cannot be done, do not split.
- Do not write about a vulnerability that is not yet fixed in a public issue, pull request or commit; [report it privately](https://github.com/ZLMediaKit/ZLMediaKit/security/advisories/new). Titles, commit messages and branch names must not reveal how to attack it either.

## After the maintainers review

- Verify bot review comments yourself before you decide whether to change anything, and reply with your reason.
- Add commits to the same branch, fixing everything in one go where possible; they are squashed when merged. New changes must also pass an independent review before you push.
- When CI fails, look at the reason first. If the problem is in `master`, update the branch after it is fixed there; a rerun alone still uses the old code.
