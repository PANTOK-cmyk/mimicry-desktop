/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#pragma once

#include <optional>
#include <QJsonObject>

namespace Mimicry {

struct ChatMeta;

struct PendingActionData {
	QString actionType;
	uint64 targetChatId = 0;
	QString targetChatName;
	QString messageText;
	QString resolvedDisplayName;
	QString status;
};

struct ChatData {
	QString id;
	QString name;
	qint64 createdAt = 0;
	QVector<QPair<QString, QString>> log;
	QVector<QPair<QString, QString>> contextLog;
	int lastJobStartIdx = 0;
	std::optional<PendingActionData> pendingAction;
	QStringList queuedMessages;
	// Server-side resumable-job handle for an in-flight turn. Persisted so a
	// freshly-rebuilt sidebar (e.g. after an account switch) can chat.resume
	// the still-running job and pick the live stream back up. Empty when idle.
	QString inFlightRequestId;
	// Last provider-reported context usage ({used, limit, breakdown}) so the
	// ring/panel survive chat switches and restarts instead of falling back
	// to the rough client estimate. Empty when no job ran in this chat yet.
	QJsonObject contextUsage;
};

class ChatStorage {
public:
	static QVector<ChatMeta> LoadIndex();
	static void SaveIndex(const QVector<ChatMeta> &index);

	static ChatData LoadChat(const QString &id);
	static void SaveChat(const ChatData &data);
	static void DeleteChat(const QString &id);
	static QString CreateChat(const QString &name);
	static std::optional<PendingActionData> LoadPendingAction(const QString &id);
	static void ClearPendingAction(const QString &id);
	static void SaveQueuedMessages(const QString &id, const QStringList &msgs);
	static QStringList LoadQueuedMessages(const QString &id);

	// Bind chat storage to a SPECIFIC account (the sidebar's own) so its path
	// and key resolve to that account regardless of the global active account
	// drifting (e.g. background sync of another account writing the wrong dir).
	static void SetAccount(qint64 accountId);

	// Rename a single chat in a SPECIFIC account's on-disk index without
	// disturbing the globally-bound account. Used by the async name-generation
	// callback, which can resolve after the user switched away (this sidebar
	// destroyed, storage rebound to another account) — so the update must be
	// account-addressed, not dependent on the current binding.
	static void RenameChatInAccount(
		qint64 accountId,
		const QString &chatId,
		const QString &name);

private:
	static qint64 s_account;
	static QString ChatsDir();
	static QString IndexPath();
	static QString ChatPath(const QString &id);
	static QByteArray EncryptData(const QByteArray &plain);
	static QByteArray DecryptData(const QByteArray &cipher);
};

} // namespace Mimicry
