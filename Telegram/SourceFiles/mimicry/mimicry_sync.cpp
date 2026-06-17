/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#include "mimicry/mimicry_sync.h"

#include "mimicry/mimicry_context.h"

#include "main/main_session.h"

#include "base/weak_ptr.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDataStream>
#include <QtCore/QDeadlineTimer>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QTimer>

#include <algorithm>
#include <optional>
#include <deque>

#include <crl/crl_on_main.h>
#include "logs.h"
#include "mimicry/mimicry_excluded_chats.h"
#include "mimicry/mimicry_rpc.h"

namespace Mimicry::Sync {
namespace {

constexpr quint32 kAuxMagic = 0x4D524758; // MRGX
constexpr quint32 kAuxVersion = 2;

[[nodiscard]] QString AuxPath(qint64 acc = 0) {
	return ((acc > 0) ? Context::RagDirForAccount(acc) : Context::RagDir()) + u"/rag_aux.bin"_q;
}

bool _coldStartConsumed = false;

QTimer *_messageDebounce = nullptr;
base::weak_ptr<Main::Session> _debounceSessionWeak;

// Watermarks for incremental sync: local Python server (crawl_sync + rag.plan_incremental).

// ── Shared queue (T1 + T2): capacity 2, payload-free ──
struct SharedQueueState {
	int depth = 0;                    // 0 = idle, 1 = executing, 2 = one waiting
	bool executing = false;
	base::weak_ptr<Main::Session> pendingSessionWeak;
};
SharedQueueState _sharedQueue;

// ── Grep queue (T3): unlimited, deduped ──
struct GrepQueueEntry {
	qint64 chatId = 0;
	base::weak_ptr<Main::Session> sessionWeak;
};
std::deque<GrepQueueEntry> _grepQueue;
QSet<qint64> _grepQueueIds;        // for O(1) dedup
QSet<qint64> _grepExecuting;       // chats currently in-flight

// ── Long-sync heartbeat (resilience, not UI) ──
int _longSyncActive = 0;
QTimer *_heartbeatTimer = nullptr;
int _heartbeatFailures = 0;

void _startSharedExecution(not_null<Main::Session*> session);

void _onSharedEventDone() {
	_sharedQueue.executing = false;
	_sharedQueue.depth = std::max(0, _sharedQueue.depth - 1);

	if (_sharedQueue.depth > 0) {
		if (const auto s = _sharedQueue.pendingSessionWeak.get()) {
			_sharedQueue.pendingSessionWeak = {};
			_startSharedExecution(not_null(s));
		} else {
			_sharedQueue.depth = 0;
		}
	}
}

void _startSharedExecution(not_null<Main::Session*> session) {
	_sharedQueue.executing = true;
	Context::RunSyncAllUnsynced(session, [] {
		_onSharedEventDone();
	});
}

void _tickGrepQueue(not_null<Main::Session*> session);

void _onGrepChatDone(qint64 chatId, not_null<Main::Session*> session) {
	_grepExecuting.remove(chatId);
	_tickGrepQueue(session);
}

void _tickGrepQueue(not_null<Main::Session*> session) {
	// Drain the queue — all grep syncs run in parallel async, but we avoid
	// launching the same chat twice.
	while (!_grepQueue.empty()) {
		auto entry = _grepQueue.front();
		_grepQueue.pop_front();
		_grepQueueIds.remove(entry.chatId);
		if (_grepExecuting.contains(entry.chatId)) {
			continue;
		}
		_grepExecuting.insert(entry.chatId);
		const auto cid = entry.chatId;
		const auto weakSession = entry.sessionWeak;
		Context::RunGrepSyncForChat(session, cid, [cid, weakSession] {
			if (const auto s = weakSession.get()) {
				_onGrepChatDone(cid, not_null(s));
			} else {
				_grepExecuting.remove(cid);
			}
		});
	}
}

} // namespace

// ═══════════════════ Aux ═══════════════════

void LoadAux(QMap<qint64, ChatAux> &out, qint64 acc) {
	out.clear();
	QFile f(AuxPath(acc));
	if (!f.open(QIODevice::ReadOnly)) {
		return;
	}
	QDataStream s(&f);
	quint32 magic = 0;
	s >> magic;
	if (magic != kAuxMagic) {
		return;
	}
	quint32 ver = 0;
	s >> ver;
	if (ver < 1 || ver > kAuxVersion) {
		return;
	}
	qint32 n = 0;
	s >> n;
	for (auto i = 0; i < n && s.status() == QDataStream::Ok; ++i) {
		ChatAux a;
		s >> a.chatId >> a.flags;
		if (ver == 1) {
			quint32 hint1 = 0;
			quint32 hint2 = 0;
			qint64 legacy1 = 0;
			qint64 legacy2 = 0;
			s >> hint1 >> hint2 >> legacy1 >> legacy2;
		}
		if (a.chatId > 0) {
			out[a.chatId] = a;
		}
	}
}

void SaveAux(const QMap<qint64, ChatAux> &data, qint64 acc) {
	QDir().mkpath(QFileInfo(AuxPath(acc)).absolutePath());
	QFile f(AuxPath(acc));
	if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		return;
	}
	QDataStream s(&f);
	s << kAuxMagic << kAuxVersion;
	s << qint32(data.size());
	for (auto it = data.begin(); it != data.end(); ++it) {
		const auto &a = it.value();
		s << a.chatId << a.flags;
	}
}

void RemoveAuxEntry(qint64 chatId) {
	if (chatId <= 0) return;
	QMap<qint64, ChatAux> map;
	LoadAux(map);
	if (map.contains(chatId)) {
		map.remove(chatId);
		SaveAux(map);
	}
}

bool IsSpammyPeerHint(const QString &typeLower, int totalMembers) {
	if (typeLower == u"private"_q) {
		return false;
	}
	if (totalMembers <= 0) {
		return false;
	}
	if (typeLower == u"channel"_q && totalMembers >= 5000) {
		return true;
	}
	if ((typeLower == u"group"_q || typeLower == u"channel"_q) && totalMembers >= 10000) {
		return true;
	}
	return false;
}

void PingServer(QObject *parent, std::function<void(bool ok)> done) {
	(void)parent;
	Mimicry::Rpc::Call(u"system.ping"_q, {}, [done](QJsonValue result, QString error) {
		const auto ok = error.isEmpty()
			&& result.toObject().value(u"pong"_q).toBool();
		if (done) {
			done(ok);
		}
	});
}

// ═══════════════════ Triggers ═══════════════════

void NotifyColdStartTrigger(not_null<Main::Session*> session) {
	if (_coldStartConsumed) {
		return;
	}
	_coldStartConsumed = true;
	// T1: push into the shared queue. The executor will query state at run time.
	PushSharedEvent(session);
}

void NotifyColdStartTrigger(
		not_null<Main::Session*> session,
		Fn<void(bool pingSucceeded)> pingHook) {
	if (_coldStartConsumed) {
		return;
	}
	_coldStartConsumed = true;
	// Ping first so the pingHook sees the result; then push.
	if (pingHook) {
		const auto weak = base::make_weak(session.get());
		PingServer(QCoreApplication::instance(), [weak, pingHook](bool ok) {
			pingHook(ok);
			if (ok) {
				if (const auto s = weak.get()) {
					PushSharedEvent(not_null(s));
				}
			}
		});
	} else {
		PushSharedEvent(session);
	}
}

void ArmIdle15Seconds(not_null<Main::Session*> session) {
	QTimer::singleShot(15000, QCoreApplication::instance(), [session] {
		NotifyColdStartTrigger(session);
	});
}

void NotifyMessageActivity(not_null<Main::Session*> session) {
	if (!_messageDebounce) {
		_messageDebounce = new QTimer(QCoreApplication::instance());
		_messageDebounce->setTimerType(Qt::CoarseTimer);
		_messageDebounce->setSingleShot(true);
		QObject::connect(_messageDebounce, &QTimer::timeout, [] {
			if (const auto s = _debounceSessionWeak.get()) {
				// T2: push into the shared queue after debounce.
				PushSharedEvent(not_null(s));
			}
		});
	}
	_debounceSessionWeak = base::make_weak(session.get());
	_messageDebounce->start(8000);
}

// Debounced activity notification; incremental planning runs server-side (rag.plan_incremental).
void NotifyNewMessageForChat(not_null<Main::Session*> session, qint64 chatId) {
	if (chatId <= 0) return;
	if (Mimicry::Excluded::IsExcluded(chatId)) {
		return;
	}
	NotifyMessageActivity(session);
}

void ResetForAccountSwitch() {
	_coldStartConsumed = false;
	_sharedQueue = {};
	_grepQueue.clear();
	_grepQueueIds.clear();
	_grepExecuting.clear();
	_longSyncActive = 0;
	_heartbeatFailures = 0;
	if (_messageDebounce) {
		_messageDebounce->stop();
	}
	_debounceSessionWeak = {};
	// Drop the per-account excluded-chats cache; next read reloads from
	// the new account's data root.
	Mimicry::Excluded::Reset();
}

// ═══════════════════ Queues ═══════════════════

void PushSharedEvent(not_null<Main::Session*> session) {
	if (!_sharedQueue.executing) {
		_sharedQueue.depth = 1;
		_startSharedExecution(session);
		return;
	}
	// Something is running. Accept one waiting slot; drop overflow.
	if (_sharedQueue.depth < 2) {
		_sharedQueue.depth = 2;
		_sharedQueue.pendingSessionWeak = base::make_weak(session.get());
	}
	// else: third trigger dropped — queued event will catch current state when it runs.
}

void PushGrepEvent(not_null<Main::Session*> session, qint64 chatId) {
	if (chatId <= 0) return;
	if (Mimicry::Excluded::IsExcluded(chatId)) {
		return;
	}
	// Dedup: already executing or already queued → drop.
	if (_grepExecuting.contains(chatId)) {
		return;
	}
	if (_grepQueueIds.contains(chatId)) {
		return;
	}
	_grepQueue.push_back({ chatId, base::make_weak(session.get()) });
	_grepQueueIds.insert(chatId);
	_tickGrepQueue(session);
}

bool IsGrepQueued(qint64 chatId) {
	return _grepQueueIds.contains(chatId) || _grepExecuting.contains(chatId);
}

void StartGrepSyncForChats(
		not_null<Main::Session*> session,
		const QVector<qint64> &chatIds) {
	for (const auto cid : chatIds) {
		PushGrepEvent(session, cid);
	}
}

// ═══════════════════ Heartbeat ═══════════════════

void NotifyLongSyncStart() {
	++_longSyncActive;
	if (_longSyncActive == 1) {
		if (!_heartbeatTimer) {
			_heartbeatTimer = new QTimer(QCoreApplication::instance());
			_heartbeatTimer->setTimerType(Qt::CoarseTimer);
			QObject::connect(_heartbeatTimer, &QTimer::timeout, [] {
				PingServer(QCoreApplication::instance(), [](bool ok) {
					if (ok) {
						_heartbeatFailures = 0;
					} else {
						++_heartbeatFailures;
						if (_heartbeatFailures >= 2) {
							LOG(("Mimicry Sync: server unresponsive during long sync (%1 consecutive failures)")
								.arg(_heartbeatFailures));
							// The executing event is responsible for its own timeout;
							// we just log here. A per-request timer catches the hang.
						}
					}
				});
			});
		}
		_heartbeatFailures = 0;
		_heartbeatTimer->start(20000);
	}
}

void NotifyLongSyncEnd() {
	if (_longSyncActive > 0) --_longSyncActive;
	if (_longSyncActive == 0 && _heartbeatTimer) {
		_heartbeatTimer->stop();
		_heartbeatFailures = 0;
	}
}

} // namespace Mimicry::Sync
