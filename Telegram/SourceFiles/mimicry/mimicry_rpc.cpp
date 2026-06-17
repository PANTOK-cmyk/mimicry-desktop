/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#include "mimicry/mimicry_rpc.h"

#include "mimicry/mimicry_server_process.h"
#include "logs.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonValue>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtCore/QUuid>

#include <atomic>

namespace Mimicry::Rpc {
namespace {

struct PendingCall {
	ResultCallback callback;
	QString streamingRequestId;
	QPointer<QTimer> timeoutTimer;
};

std::atomic<qint64> _nextId{ 1 };
QHash<qint64, PendingCall> _pending;

struct StreamListener {
	QString eventMethod;
	NotificationHandler handler;
};
QHash<QString, StreamListener> _streamingListeners;  // request_id -> listener

bool _initialized = false;

void writeMessage(const QJsonObject &msg) {
	const auto bytes = QJsonDocument(msg).toJson(QJsonDocument::Compact);
	ServerProcess::Instance().writeLine(bytes);
}

void onLineReceived(QByteArray line) {
	const auto doc = QJsonDocument::fromJson(line);
	if (!doc.isObject()) {
		LOG(("Mimicry RPC: dropped malformed line: %1")
			.arg(QString::fromUtf8(line.left(200))));
		return;
	}
	const auto obj = doc.object();
	const auto idVal = obj.value(u"id"_q);
	const auto method = obj.value(u"method"_q).toString();

	if (idVal.isNull() || idVal.isUndefined()) {
		// Notification: no id, has method. Routed to the per-request
		// streaming listener whose request_id matches `params.request_id`.
		if (method.isEmpty()) return;
		const auto params = obj.value(u"params"_q).toObject();
		const auto reqId = params.value(u"request_id"_q).toString();
		if (reqId.isEmpty()) return;
		auto it = _streamingListeners.find(reqId);
		if (it != _streamingListeners.end()
				&& it->eventMethod == method
				&& it->handler) {
			// Copy the handler before invoking. A handler may call
			// StopListening (directly, or via a stream's finalize step on a
			// "done" event) which erases this very listener — destroying the
			// std::function and its captures while it is still executing on the
			// stack. Dereferencing a captured QPointer afterwards is a
			// use-after-free (atomic refcount read on freed memory). The local
			// copy keeps the captures alive until the call returns.
			auto handler = it->handler;
			handler(params);
		}
		return;
	}

	// Response (success or error).
	const auto numericId = idVal.toVariant().toLongLong();
	auto it = _pending.find(numericId);
	if (it == _pending.end()) {
		// Late or unsolicited response — ignore.
		return;
	}
	auto pending = std::move(it.value());
	_pending.erase(it);

	// Stop the timeout timer for this call; the response beat it.
	if (pending.timeoutTimer) {
		pending.timeoutTimer->stop();
		pending.timeoutTimer->deleteLater();
	}

	// Drop any streaming listener tied to this call.
	if (!pending.streamingRequestId.isEmpty()) {
		_streamingListeners.remove(pending.streamingRequestId);
	}

	const auto error = obj.value(u"error"_q);
	if (!error.isNull() && !error.isUndefined()) {
		const auto errObj = error.toObject();
		const auto msg = errObj.value(u"message"_q).toString(u"unknown error"_q);
		if (pending.callback) pending.callback({}, msg);
		return;
	}

	if (pending.callback) {
		pending.callback(obj.value(u"result"_q), QString());
	}
}

void failPending(qint64 id, const QString &reason) {
	auto it = _pending.find(id);
	if (it == _pending.end()) return;
	auto pending = std::move(it.value());
	_pending.erase(it);
	if (pending.timeoutTimer) {
		pending.timeoutTimer->stop();
		pending.timeoutTimer->deleteLater();
	}
	if (!pending.streamingRequestId.isEmpty()) {
		_streamingListeners.remove(pending.streamingRequestId);
	}
	if (pending.callback) pending.callback({}, reason);
}

void onProcessExit(int exitCode) {
	if (_pending.isEmpty() && _streamingListeners.isEmpty()) return;
	LOG(("Mimicry RPC: child exited (code=%1), failing %2 pending calls and "
		 "%3 streaming listeners")
		.arg(exitCode).arg(_pending.size()).arg(_streamingListeners.size()));

	// Tell every streaming listener the channel died so UI consumers can
	// surface an error bubble without waiting for a final response.
	auto streams = std::move(_streamingListeners);
	_streamingListeners.clear();
	for (auto &it : streams) {
		if (!it.handler) continue;
		QJsonObject errEvent;
		errEvent[u"type"_q] = u"error"_q;
		errEvent[u"reason"_q] = u"server_exited"_q;
		it.handler(errEvent);
	}

	auto pending = std::move(_pending);
	_pending.clear();
	for (auto &p : pending) {
		if (p.timeoutTimer) {
			p.timeoutTimer->stop();
			p.timeoutTimer->deleteLater();
		}
		if (p.callback) p.callback({}, u"server_exited"_q);
	}
}

void armTimeout(qint64 id, int timeoutMs) {
	if (timeoutMs <= 0) return;
	auto *timer = new QTimer(QCoreApplication::instance());
	timer->setSingleShot(true);
	QObject::connect(timer, &QTimer::timeout, timer, [id] {
		failPending(id, u"rpc_timeout"_q);
	});
	auto it = _pending.find(id);
	if (it != _pending.end()) {
		it.value().timeoutTimer = timer;
	}
	timer->start(timeoutMs);
}

void ensureReady() {
	if (_initialized) return;
	_initialized = true;
	auto &proc = ServerProcess::Instance();
	proc.setLineHandler([](QByteArray line) { onLineReceived(std::move(line)); });
	proc.setExitHandler([](int code) { onProcessExit(code); });
	proc.start();
}

} // namespace

void Initialize() {
	ensureReady();
}

void Shutdown() {
	if (!_initialized) return;
	_initialized = false;
	for (auto &p : _pending) {
		if (p.timeoutTimer) {
			p.timeoutTimer->stop();
			p.timeoutTimer->deleteLater();
		}
	}
	_pending.clear();
	_streamingListeners.clear();
}

void Call(
		const QString &method,
		const QJsonObject &params,
		ResultCallback callback,
		int timeoutMs) {
	ensureReady();
	const auto id = _nextId.fetch_add(1);
	QJsonObject msg;
	msg[u"jsonrpc"_q] = u"2.0"_q;
	msg[u"method"_q] = method;
	msg[u"params"_q] = params;
	msg[u"id"_q] = double(id);

	_pending[id] = PendingCall{ std::move(callback), QString(), nullptr };
	armTimeout(id, timeoutMs);
	writeMessage(msg);
}

QString CallStreaming(
		const QString &method,
		QJsonObject params,
		const QString &eventNotificationMethod,
		NotificationHandler eventCallback,
		ResultCallback finalCallback,
		int timeoutMs) {
	ensureReady();
	const auto requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
	params[u"request_id"_q] = requestId;

	_streamingListeners.insert(
		requestId,
		StreamListener{ eventNotificationMethod, std::move(eventCallback) });

	const auto id = _nextId.fetch_add(1);
	QJsonObject msg;
	msg[u"jsonrpc"_q] = u"2.0"_q;
	msg[u"method"_q] = method;
	msg[u"params"_q] = params;
	msg[u"id"_q] = double(id);

	_pending[id] = PendingCall{ std::move(finalCallback), requestId, nullptr };
	armTimeout(id, timeoutMs);
	writeMessage(msg);
	return requestId;
}

void CancelStreaming(const QString &requestId) {
	if (requestId.isEmpty()) return;
	QJsonObject params;
	params[u"request_id"_q] = requestId;
	Call(u"chat.cancel"_q, params, nullptr);
}

void ResumeStreaming(
		const QString &requestId,
		QJsonObject params,
		const QString &eventNotificationMethod,
		NotificationHandler eventCallback,
		ResultCallback snapshotCallback,
		int timeoutMs) {
	ensureReady();
	if (requestId.isEmpty()) {
		if (snapshotCallback) snapshotCallback({}, u"empty_request_id"_q);
		return;
	}
	params[u"request_id"_q] = requestId;

	// Live listener for ongoing events. It must OUTLIVE the chat.resume
	// response (which only carries the buffered snapshot), so the pending
	// entry below carries no streamingRequestId — the response handler won't
	// drop this listener. It's removed explicitly via StopListening.
	_streamingListeners.insert(
		requestId,
		StreamListener{ eventNotificationMethod, std::move(eventCallback) });

	const auto id = _nextId.fetch_add(1);
	QJsonObject msg;
	msg[u"jsonrpc"_q] = u"2.0"_q;
	msg[u"method"_q] = u"chat.resume"_q;
	msg[u"params"_q] = params;
	msg[u"id"_q] = double(id);

	_pending[id] = PendingCall{ std::move(snapshotCallback), QString(), nullptr };
	armTimeout(id, timeoutMs);
	writeMessage(msg);
}

void StopListening(const QString &requestId) {
	if (requestId.isEmpty()) return;
	_streamingListeners.remove(requestId);
}

} // namespace Mimicry::Rpc
