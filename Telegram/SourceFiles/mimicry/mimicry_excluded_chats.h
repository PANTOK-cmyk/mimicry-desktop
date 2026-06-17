/*
This file is part of Mimicry,
a Telegram Desktop modification.

Excluded-chats list: a per-account allow/deny gate that is enforced
ENTIRELY ON THE CLIENT, never sent to the server.

The privacy claim "your messages never reach our infrastructure" depends
on this list never being serialized into any RPC payload. Every outbound
crawler/RAG call must pass its chat-id list through Excluded::Filter()
before sending. The list lives at:

    <mimicry_rag>/account_<id>/excluded_chats.bin

…encrypted with the same per-account Fernet key the rest of the local
data uses. The C++ source is GPL-required public, so an auditor can
verify by reading this file that excluded chats really are excluded.

When a chat is newly excluded the client also issues `rag.purge_chat`
over RPC to wipe whatever the server already has for it.
*/
#pragma once

#include <QtCore/QSet>
#include <QtCore/QVector>

namespace Mimicry::Excluded {

// Load the active account's list from disk (idempotent; does its own
// caching). All other functions auto-load if needed.
void EnsureLoaded();

// Drop the in-RAM cache. Call on account switch (the next read or write
// re-loads from the new account's data root).
void Reset();

[[nodiscard]] bool IsExcluded(qint64 chatId);
[[nodiscard]] QSet<qint64> All();

// Toggle the excluded state of a single chat. When `excluded` is true
// AND the chat wasn't already excluded, an `rag.purge_chat` RPC is fired
// asynchronously to wipe server-side state for that chat.
void SetExcluded(qint64 chatId, bool excluded);

// Defensive helpers: scrub excluded chats from any list before it reaches
// the server. Use these at every RPC outbound site that names chats.
[[nodiscard]] QVector<qint64> Filter(const QVector<qint64> &ids);
[[nodiscard]] QSet<qint64> Filter(const QSet<qint64> &ids);

} // namespace Mimicry::Excluded
