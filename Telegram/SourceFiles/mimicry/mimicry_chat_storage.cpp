/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#include "mimicry/mimicry_chat_storage.h"
#include "mimicry/mimicry_sidebar.h"
#include "mimicry/mimicry_context.h"
#include "mimicry/mimicry_fernet.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QUuid>
#include <QtCore/QDateTime>

#include "logs.h"

namespace Mimicry {

qint64 ChatStorage::s_account = 0;

void ChatStorage::SetAccount(qint64 accountId) {
	s_account = accountId;
}

void ChatStorage::RenameChatInAccount(
		qint64 accountId,
		const QString &chatId,
		const QString &name) {
	if (accountId <= 0 || chatId.isEmpty() || name.isEmpty()) {
		return;
	}
	const auto prev = s_account;
	s_account = accountId;
	auto index = LoadIndex();
	bool changed = false;
	for (auto &m : index) {
		if (m.id == chatId) {
			if (m.name != name) {
				m.name = name;
				changed = true;
			}
			break;
		}
	}
	if (changed) {
		SaveIndex(index);
	}
	s_account = prev;
}

QString ChatStorage::ChatsDir() {
	// Bound to the sidebar's OWN account (see SetAccount), independent of the
	// global active account — so a drifting active account (background sync of
	// another account) can never misdirect these saves to the wrong folder.
	// Falls back to the resolving RagDir() only if no account is bound yet.
	const auto dir = ((s_account > 0)
		? Context::RagDirForAccount(s_account)
		: Context::RagDir()) + u"/chats"_q;
	QDir().mkpath(dir);
	return dir;
}

QString ChatStorage::IndexPath() {
	return ChatsDir() + u"/index.enc"_q;
}

QString ChatStorage::ChatPath(const QString &id) {
	return ChatsDir() + u"/"_q + id + u".enc"_q;
}

QByteArray ChatStorage::EncryptData(const QByteArray &plain) {
	const auto key = ((s_account > 0)
		? Context::EnsureRagKeyForAccount(s_account)
		: Context::EnsureRagKey()).toLatin1();
	return Fernet::Encrypt(key, plain);
}

QByteArray ChatStorage::DecryptData(const QByteArray &cipher) {
	const auto key = ((s_account > 0)
		? Context::EnsureRagKeyForAccount(s_account)
		: Context::EnsureRagKey()).toLatin1();
	return Fernet::Decrypt(key, cipher);
}

QVector<ChatMeta> ChatStorage::LoadIndex() {
	QVector<ChatMeta> result;
	QFile f(IndexPath());
	if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
		return result;
	}
	const auto cipher = f.readAll();
	f.close();
	if (cipher.isEmpty()) return result;

	const auto plain = DecryptData(cipher);
	if (plain.isEmpty()) {
		LOG(("Mimicry ChatStorage: failed to decrypt index"));
		return result;
	}

	const auto doc = QJsonDocument::fromJson(plain);
	for (const auto &v : doc.array()) {
		const auto obj = v.toObject();
		ChatMeta m;
		m.id = obj[u"id"_q].toString();
		m.name = obj[u"name"_q].toString();
		m.createdAt = static_cast<qint64>(obj[u"created_at"_q].toDouble(0));
		m.lastOpened = static_cast<qint64>(obj[u"last_opened"_q].toDouble(0));
		m.pinned = obj[u"pinned"_q].toBool(false);
		m.jobStatus = obj[u"job_status"_q].toInt(0);
		if (!m.id.isEmpty()) {
			result.append(m);
		}
	}

	std::sort(result.begin(), result.end(), [](const ChatMeta &a, const ChatMeta &b) {
		if (a.pinned != b.pinned) return a.pinned > b.pinned;
		return a.lastOpened > b.lastOpened;
	});

	return result;
}

void ChatStorage::SaveIndex(const QVector<ChatMeta> &index) {
	QJsonArray arr;
	for (const auto &m : index) {
		QJsonObject obj;
		obj[u"id"_q] = m.id;
		obj[u"name"_q] = m.name;
		obj[u"created_at"_q] = static_cast<double>(m.createdAt);
		obj[u"last_opened"_q] = static_cast<double>(m.lastOpened);
		obj[u"pinned"_q] = m.pinned;
		if (m.jobStatus != 0) {
			obj[u"job_status"_q] = m.jobStatus;
		}
		arr.append(obj);
	}

	const auto plain = QJsonDocument(arr).toJson(QJsonDocument::Compact);
	const auto cipher = EncryptData(plain);

	QFile f(IndexPath());
	if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		f.write(cipher);
	}
}

ChatData ChatStorage::LoadChat(const QString &id) {
	ChatData data;
	data.id = id;

	QFile f(ChatPath(id));
	if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
		return data;
	}
	const auto cipher = f.readAll();
	f.close();
	if (cipher.isEmpty()) return data;

	const auto plain = DecryptData(cipher);
	if (plain.isEmpty()) {
		LOG(("Mimicry ChatStorage: failed to decrypt chat %1").arg(id));
		return data;
	}

	const auto doc = QJsonDocument::fromJson(plain);
	const auto obj = doc.object();
	data.name = obj[u"name"_q].toString();
	data.createdAt = static_cast<qint64>(obj[u"created_at"_q].toDouble(0));
	for (const auto &v : obj[u"log"_q].toArray()) {
		const auto entry = v.toObject();
		data.log.append({entry[u"role"_q].toString(), entry[u"text"_q].toString()});
	}
	for (const auto &v : obj[u"context_log"_q].toArray()) {
		const auto entry = v.toObject();
		data.contextLog.append({entry[u"role"_q].toString(), entry[u"text"_q].toString()});
	}
	data.lastJobStartIdx = obj[u"last_job_start"_q].toInt(0);

	if (obj.contains(u"pending_action"_q)) {
		const auto pa = obj[u"pending_action"_q].toObject();
		PendingActionData pad;
		pad.actionType = pa[u"action_type"_q].toString();
		pad.targetChatId = static_cast<uint64>(pa[u"target_chat_id"_q].toDouble(0));
		pad.targetChatName = pa[u"target_chat_name"_q].toString();
		pad.messageText = pa[u"message_text"_q].toString();
		pad.resolvedDisplayName = pa[u"resolved_name"_q].toString();
		pad.status = pa[u"status"_q].toString();
		data.pendingAction = pad;
	}

	for (const auto &v : obj[u"queued_messages"_q].toArray()) {
		const auto s = v.toString();
		if (!s.isEmpty()) data.queuedMessages.append(s);
	}

	data.inFlightRequestId = obj[u"in_flight_request_id"_q].toString();
	data.contextUsage = obj[u"context_usage"_q].toObject();

	return data;
}

void ChatStorage::SaveChat(const ChatData &data) {
	QJsonArray logArr;
	for (const auto &p : data.log) {
		QJsonObject entry;
		entry[u"role"_q] = p.first;
		entry[u"text"_q] = p.second;
		logArr.append(entry);
	}
	QJsonArray ctxArr;
	for (const auto &p : data.contextLog) {
		QJsonObject entry;
		entry[u"role"_q] = p.first;
		entry[u"text"_q] = p.second;
		ctxArr.append(entry);
	}

	QJsonObject obj;
	obj[u"id"_q] = data.id;
	obj[u"name"_q] = data.name;
	obj[u"created_at"_q] = static_cast<double>(data.createdAt);
	obj[u"log"_q] = logArr;
	obj[u"context_log"_q] = ctxArr;
	obj[u"last_job_start"_q] = data.lastJobStartIdx;

	if (data.pendingAction.has_value()) {
		const auto &pa = *data.pendingAction;
		QJsonObject paObj;
		paObj[u"action_type"_q] = pa.actionType;
		paObj[u"target_chat_id"_q] = static_cast<double>(pa.targetChatId);
		paObj[u"target_chat_name"_q] = pa.targetChatName;
		paObj[u"message_text"_q] = pa.messageText;
		if (!pa.resolvedDisplayName.isEmpty()) {
			paObj[u"resolved_name"_q] = pa.resolvedDisplayName;
		}
		if (!pa.status.isEmpty()) {
			paObj[u"status"_q] = pa.status;
		}
		obj[u"pending_action"_q] = paObj;
	}

	if (!data.queuedMessages.isEmpty()) {
		QJsonArray qArr;
		for (const auto &m : data.queuedMessages) qArr.append(m);
		obj[u"queued_messages"_q] = qArr;
	}

	if (!data.inFlightRequestId.isEmpty()) {
		obj[u"in_flight_request_id"_q] = data.inFlightRequestId;
	}
	if (!data.contextUsage.isEmpty()) {
		obj[u"context_usage"_q] = data.contextUsage;
	}

	const auto plain = QJsonDocument(obj).toJson(QJsonDocument::Compact);
	const auto cipher = EncryptData(plain);

	QFile f(ChatPath(data.id));
	if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		f.write(cipher);
	}
}

void ChatStorage::DeleteChat(const QString &id) {
	QFile::remove(ChatPath(id));
}

QString ChatStorage::CreateChat(const QString &name) {
	const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
	const auto now = QDateTime::currentSecsSinceEpoch();

	ChatData data;
	data.id = id;
	data.name = name;
	data.createdAt = now;
	SaveChat(data);

	return id;
}

std::optional<PendingActionData> ChatStorage::LoadPendingAction(const QString &id) {
	const auto data = LoadChat(id);
	return data.pendingAction;
}

void ChatStorage::ClearPendingAction(const QString &id) {
	auto data = LoadChat(id);
	if (data.pendingAction.has_value()) {
		data.pendingAction.reset();
		SaveChat(data);
	}
}

void ChatStorage::SaveQueuedMessages(const QString &id, const QStringList &msgs) {
	auto data = LoadChat(id);
	data.queuedMessages = msgs;
	SaveChat(data);
}

QStringList ChatStorage::LoadQueuedMessages(const QString &id) {
	return LoadChat(id).queuedMessages;
}

} // namespace Mimicry
