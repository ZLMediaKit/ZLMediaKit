# Instructions for AI agents

ZLMediaKit is a C++11 streaming media server and SDK. It runs unattended on public networks, so memory safety, thread ownership and performance matter more than anything else.

Follow these steps in order:

1. Read [docs/coding.md](docs/coding.md) before you write code.
2. Find out why the problem happens. Do not change code before you can explain the cause.
3. Read [docs/testing.md](docs/testing.md), then write a test that fails without your change.
4. Make the change, and run all tests.
5. Check your own diff against [docs/review.md](docs/review.md). Fix what you find, then check again.
6. Read [docs/pull-request.md](docs/pull-request.md) before you commit or open a pull request.

Ask the user before you push, open a pull request, or post anything on GitHub.

When you translate comments, settings or documents, follow [.agent/skills/translation/SKILL.md](.agent/skills/translation/SKILL.md).

## Where things are

| Path | Content |
| :-- | :-- |
| `src/` | Core library: protocols, protocol conversion, recording, pull and push |
| `ext-codec/` | Codec plugins |
| `webrtc/`, `srt/` | WebRTC and SRT |
| `server/` | `MediaServer`: HTTP API, web hooks, configuration |
| `api/` | C API |
| `tests/` | Tests and manual tools |
| `3rdpart/` | Mostly submodules. Change those in their own repositories |

How the code works: <https://docs.zlmediakit.com/reference/architecture>
