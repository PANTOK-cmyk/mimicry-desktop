/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#pragma once

#include "base/assertion.h"

#include <QtCore/QMap>
#include <QtCore/QSet>
#include <QtCore/QVector>

#include <functional>
#include <optional>

class QObject;

namespace Main {
class Session;
} // namespace Main

namespace Mimicry::Sync {

// Opaque per-chat aux (machine-local binary; not inside chat_*.enc).
// Profile/group/spammy flags are client UX hints only; incremental watermarks
// live in the local Python server's per-shard crawl_sync table.
struct ChatAux {
	qint64 chatId = 0;
	quint32 flags = 0;
};

// Bits in ChatAux.flags (persisted in rag_aux.bin).
inline constexpr quint32 kAuxFlagSpammy = 1u << 0;
inline constexpr quint32 kAuxFlagProfiled = 1u << 1;
inline constexpr quint32 kAuxFlagGrouped = 1u << 2;

enum class SyncTrigger : uchar {
	ColdStart = 0,
	NewMessage = 1,
	Grep = 2,
};

void LoadAux(QMap<qint64, ChatAux> &out, qint64 acc = 0);
void SaveAux(const QMap<qint64, ChatAux> &data, qint64 acc = 0);

void RemoveAuxEntry(qint64 chatId);

// Stream-gap threshold: chat is not considered dirty if newestMsgTs - lastSealedTs
// is below this. Matches the server Rhythm Engine's monologue/reply thresholds.
constexpr qint64 kStreamGapThresholdSeconds = 4 * 60 * 60; // 4h

// T1: once per process, first of idle15 / chatOpen1.5s / first sidebar stream.
void NotifyColdStartTrigger(not_null<Main::Session*> session);
void NotifyColdStartTrigger(
	not_null<Main::Session*> session,
	Fn<void(bool pingSucceeded)> pingHook);

void ArmIdle15Seconds(not_null<Main::Session*> session);

// T2: debounced (not every message).
void NotifyMessageActivity(not_null<Main::Session*> session);

// T2b: marks incremental sync needed, coalesces into NotifyMessageActivity.
void NotifyNewMessageForChat(not_null<Main::Session*> session, qint64 chatId);

// Reset on account switch — clears cold-start flag, queues, session-scoped state.
void ResetForAccountSwitch();

// ═══════════════════ Queues ═══════════════════

// Shared queue (T1+T2): capacity 2, drops overflow. Payload-free.
// When the slot advances from waiting to executing, the callback queries current state.
void PushSharedEvent(not_null<Main::Session*> session);

// Grep queue (T3): unlimited, deduped by chat_id.
void PushGrepEvent(not_null<Main::Session*> session, qint64 chatId);

// Whether a chat has a grep sync currently running/queued (for external checks).
[[nodiscard]] bool IsGrepQueued(qint64 chatId);

// T3: grep kickoff kept for existing call sites; internally routes through the grep queue.
void StartGrepSyncForChats(
	not_null<Main::Session*> session,
	const QVector<qint64> &chatIds);

bool IsSpammyPeerHint(const QString &typeLower, int totalMembers);

// Ping → then run callback (sidebar: do not block forever — caller uses short timeout).
void PingServer(QObject *parent, std::function<void(bool ok)> done);

// Heartbeat: when sync is active, pings /rag/status every 20s. Two consecutive failures
// log a warning (resilience — detect silent hangs). Managed internally.
void NotifyLongSyncStart();
void NotifyLongSyncEnd();

} // namespace Mimicry::Sync
