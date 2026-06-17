/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#include "mimicry/mimicry_excluded_chats.h"

#include "mimicry/mimicry_context.h"
#include "mimicry/mimicry_fernet.h"
#include "mimicry/mimicry_rpc.h"
#include "logs.h"

#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonObject>

namespace Mimicry::Excluded {
namespace {

constexpr quint32 kMagic = 0x4D584C44; // "MXLD"
constexpr quint32 kVersion = 1;

QSet<qint64> _excluded;
bool _loaded = false;

[[nodiscard]] QString Path() {
	return Context::RagDir() + u"/excluded_chats.bin"_q;
}

[[nodiscard]] QString TmpPath() {
	return Path() + u".tmp"_q;
}

void WriteToDisk() {
	QByteArray plain;
	{
		QDataStream s(&plain, QIODevice::WriteOnly);
		s.setByteOrder(QDataStream::LittleEndian);
		s << kMagic << kVersion << qint32(_excluded.size());
		for (const auto id : _excluded) {
			s << id;
		}
	}

	const auto key = Context::EnsureRagKey().toLatin1();
	const auto cipher = Fernet::Encrypt(key, plain);
	if (cipher.isEmpty()) {
		LOG(("Mimicry Excluded: failed to encrypt excluded list"));
		return;
	}

	QDir().mkpath(QFileInfo(Path()).absolutePath());
	const auto tmp = TmpPath();
	{
		QFile f(tmp);
		if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			LOG(("Mimicry Excluded: cannot open tmp file for write"));
			return;
		}
		f.write(cipher);
	}
	const auto target = Path();
	QFile::remove(target);
	if (!QFile::rename(tmp, target)) {
		LOG(("Mimicry Excluded: tmp->target rename failed"));
		QFile::remove(tmp);
	}
}

void ReadFromDisk() {
	_excluded.clear();
	const auto path = Path();
	QFile f(path);
	if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
		return;
	}
	const auto cipher = f.readAll();
	f.close();
	if (cipher.isEmpty()) return;

	const auto key = Context::EnsureRagKey().toLatin1();
	const auto plain = Fernet::Decrypt(key, cipher);
	if (plain.isEmpty()) {
		LOG(("Mimicry Excluded: failed to decrypt excluded list"));
		return;
	}

	QDataStream s(plain);
	s.setByteOrder(QDataStream::LittleEndian);
	quint32 magic = 0;
	quint32 version = 0;
	s >> magic >> version;
	if (magic != kMagic || version != kVersion) {
		LOG(("Mimicry Excluded: unknown format magic=%1 version=%2")
			.arg(magic).arg(version));
		return;
	}
	qint32 count = 0;
	s >> count;
	for (qint32 i = 0; i < count && s.status() == QDataStream::Ok; ++i) {
		qint64 id = 0;
		s >> id;
		if (id > 0) _excluded.insert(id);
	}
}

void IssueServerPurge(qint64 chatId) {
	if (chatId <= 0) return;
	QJsonObject params;
	params[u"chat_id"_q] = static_cast<double>(chatId);
	Mimicry::Rpc::Call(
		u"rag.purge_chat"_q,
		params,
		[chatId](QJsonValue, QString error) {
			if (!error.isEmpty()) {
				LOG(("Mimicry Excluded: purge_chat(%1) failed: %2")
					.arg(chatId).arg(error));
			}
		});
}

} // namespace

void EnsureLoaded() {
	if (_loaded) return;
	ReadFromDisk();
	_loaded = true;
}

void Reset() {
	_excluded.clear();
	_loaded = false;
}

bool IsExcluded(qint64 chatId) {
	if (chatId <= 0) return false;
	EnsureLoaded();
	return _excluded.contains(chatId);
}

QSet<qint64> All() {
	EnsureLoaded();
	return _excluded;
}

void SetExcluded(qint64 chatId, bool excluded) {
	if (chatId <= 0) return;
	EnsureLoaded();
	const auto wasExcluded = _excluded.contains(chatId);
	if (excluded == wasExcluded) return;

	if (excluded) {
		_excluded.insert(chatId);
	} else {
		_excluded.remove(chatId);
	}
	WriteToDisk();

	if (excluded) {
		// New addition: tell the server to drop whatever it already had
		// for this chat. The list itself is never sent — only the chat
		// id, which the server already knew about anyway.
		IssueServerPurge(chatId);
	}
}

QVector<qint64> Filter(const QVector<qint64> &ids) {
	EnsureLoaded();
	if (_excluded.isEmpty()) return ids;
	QVector<qint64> out;
	out.reserve(ids.size());
	for (const auto id : ids) {
		if (!_excluded.contains(id)) out.append(id);
	}
	return out;
}

QSet<qint64> Filter(const QSet<qint64> &ids) {
	EnsureLoaded();
	if (_excluded.isEmpty()) return ids;
	QSet<qint64> out = ids;
	for (const auto id : _excluded) {
		out.remove(id);
	}
	return out;
}

} // namespace Mimicry::Excluded
