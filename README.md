# Mimicry Desktop

A Telegram Desktop fork with a built-in AI agent that reads your own chats, learns how you talk, and helps you manage conversations — locally, inside the client.

This repo is the **desktop client**. It's a fork of [Telegram Desktop](https://github.com/telegramdesktop/tdesktop); the Mimicry integration lives under `Telegram/SourceFiles/mimicry/`.

## Build
Standard Telegram Desktop build. Provide your own Telegram API credentials:
`-D TDESKTOP_API_ID=<id> -D TDESKTOP_API_HASH=<hash>` — see https://core.telegram.org/api/obtaining_api_id

Build instructions: https://github.com/telegramdesktop/tdesktop/tree/dev/docs

## License
GPLv3, inherited from Telegram Desktop. See `Telegram/LICENSE` and `Telegram/LEGAL`.

— ybr · usemimicry.ai
