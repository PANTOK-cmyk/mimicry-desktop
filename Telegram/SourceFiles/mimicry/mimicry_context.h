/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#pragma once

#include <QString>
#include <QVector>
#include <QDateTime>
#include <QJsonObject>

class History;
class PeerData;

namespace Main { class Session; }
namespace Window { class SessionController; }

namespace Mimicry {

[[nodiscard]] QString FilterSensitive(const QString &text);

struct ChatMessage {
	QString sender;
	QString username;
	QString text;
	QDateTime timestamp;
	bool outgoing = false;
};

class Context {
public:
	static QVector<ChatMessage> gather(
		not_null<History*> history,
		int limit = 30);

	static QString format(const QVector<ChatMessage> &messages);
	static QString peerName(not_null<History*> history);

	static void SyncGlobalRag(not_null<Main::Session*> session);
	static void RequestNextCrawlerCommand(
		not_null<Main::Session*> session,
		const QString &grepJobId = QString());

	static void SendMessageToChat(
		not_null<Main::Session*> session,
		uint64 chatId,
		const QString &chatName,
		const QString &text,
		Fn<void(bool ok, const QString &info)> callback);

	static void NotifyMessageEdited(
		not_null<PeerData*> peer,
		TimeId timestamp,
		const QString &oldText,
		const QString &newText);

	static void NotifyMessageDeleted(
		not_null<PeerData*> peer,
		TimeId timestamp,
		const QString &text);

	// Chat lifecycle: full chat cleared or removed.
	static void NotifyHistoryCleared(not_null<PeerData*> peer);
	static void NotifyChatRemoved(qint64 chatId, qint64 acc = 0);

	static void CheckAndSync(
		not_null<Main::Session*> session,
		Fn<void(bool pingSucceeded)> pingHook = nullptr);

	// The two-step executor for the shared queue (T1 + T2).
	// Step 1 = completeness (shards/profiles/groups), Step 2 = incremental.
	// Calls `done` when both steps finish (or abort).
	static void RunSyncAllUnsynced(
		not_null<Main::Session*> session,
		Fn<void()> done);

	// Grep queue entry (T3): sync one chat. `done` fires when complete.
	static void RunGrepSyncForChat(
		not_null<Main::Session*> session,
		qint64 chatId,
		Fn<void()> done);

	/** Grep (T3): sync only these chats; bypasses global queue semantics. */
	static void SyncGlobalRagForChatIds(
		not_null<Main::Session*> session,
		const QVector<qint64> &chatIds);
	static void CheckAndAssignGroups(not_null<Main::Session*> session);

	// Fetch model list from server + cache in settings and disk.
	static void SyncModels(Fn<void(bool ok)> callback = nullptr);

	// The "Select Models" (favorite models) box — shared by Settings and
	// the sidebar model menu's "Add models" row.
	static void ShowModelsBox(not_null<Window::SessionController*> controller);

	// On-demand: server requests real-time MTP messages mid-stream.
	static void FetchAndProvideHistory(
		not_null<Main::Session*> session,
		qint64 chatId,
		int limit,
		const QString &date,
		const QString &rid);

	// Save a server-encrypted shard blob to disk (wraps with client key).
	static void SaveShardToDisk(const QString &filename, const QByteArray &serverEncBlob, qint64 acc = 0);
	static QByteArray StripClientLayer(const QString &filename, qint64 acc = 0);

	static void FetchKnownChatIds(Fn<void(QSet<qint64> ids)> callback);

	static bool FilterSensitiveData;
	static QString EnsureRagKey();

	// Per-account scoping. Call when active Telegram session changes.
	// Also called implicitly at first use. Switches RagDir() to the account-scoped folder.
	static void SetActiveAccount(qint64 accountIndex);
	static qint64 ActiveAccount();

	// Session reset on launch: drop any stale server state for this client.
	static void ResetServerSession(Fn<void(bool ok)> callback = nullptr);

	// Public so mimicry_sync.cpp can compose paths from it.
	static QString RagDir();

	// Account-EXPLICIT variants — resolve the dir/key for a SPECIFIC account,
	// independent of the global active account. Chat storage uses these so a
	// drifting active account (e.g. background sync of another account) can
	// never misdirect a sidebar's saves to the wrong account's folder.
	static QString RagDirForAccount(qint64 accountIndex);
	static QString EnsureRagKeyForAccount(qint64 accountIndex);

private:
	static QByteArray ReadBlobFile(const QString &name, qint64 acc = 0);
	static void WriteBlobFile(const QString &name, const QByteArray &data, qint64 acc = 0);
	static QByteArray WrapClientLayer(const QByteArray &serverEncBlob, qint64 acc = 0);
};

} // namespace Mimicry
