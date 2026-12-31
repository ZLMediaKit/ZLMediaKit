# Commit and pull request rules

- One pull request solves one problem. Fix every place with the same cause. Put problems with other causes in their own pull requests.
- Write commit messages and pull request titles in English: `fix(rtp): release the ports if RtpServer fails to start`.
- Types: `fix`, `feat`, `perf`, `refactor`, `docs`, `test`, `ci`.
- Fill in every item of the pull request template. The description may be in Chinese or English.
- Describe only what you tested. If you could not test something, say so.
- Name the code that AI wrote, and the source and license of any code you copied. Code under the GPL or another license that conflicts with MIT cannot be merged.
- Describe changes to the API, settings or public C++ methods, and what users must do.
- Do not commit build output, local settings, passwords, or addresses of customers.
- Never describe an unfixed vulnerability in a public issue, pull request or commit. [Report it privately](https://github.com/ZLMediaKit/ZLMediaKit/security/advisories/new).
- After a review, add commits to the same branch. They are squashed when the pull request is merged.
