/*
This file is part of Mimicry,
a Telegram Desktop modification.

JSON-RPC 2.0 client over the local stdio connection to the Mimicry agent
server (managed by mimicry_server_process). Provides:

- Mimicry::Rpc::Call(method, params, callback) — standard request/response.
- Mimicry::Rpc::CallStreaming(...) — for chat.send-style methods that emit
  many notifications before returning a final result.

Initialize() must be called once at app startup AFTER ServerProcess::start().
*/
#pragma once

#include "base/basic_types.h"

#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QString>

#include <functional>

namespace Mimicry::Rpc {

using ResultCallback = std::function<void(QJsonValue result, QString error)>;
using NotificationHandler = std::function<void(QJsonObject params)>;

// Wire up to ServerProcess and spawn the Python child if needed. Idempotent.
void Initialize();

// Drop all pending callbacks and notification handlers. Called at shutdown.
void Shutdown();

// Send a JSON-RPC request. Callback fires with `result` on success or
// `error` set to a human-readable string on failure. Either is empty/null
// when the other is set.
//
// `timeoutMs` (default 60s, 0 = no timeout) bounds the wait for a final
// response. On timeout the callback is invoked with `error="rpc_timeout"`
// and any matching pending entry / streaming listener is dropped. Use 0
// for long-running calls like `chat.send` that legitimately stream for
// many minutes — see `CallStreaming`.
void Call(
	const QString &method,
	const QJsonObject &params,
	ResultCallback callback = nullptr,
	int timeoutMs = 60'000);

// Streaming variant. The caller's `params` is augmented with a fresh
// "request_id" string (overwriting any existing one) used to filter
// notifications. `eventCallback` fires for every notification matching
// `eventNotificationMethod` whose params contain that request_id.
// `finalCallback` fires once when the method returns its final response.
//
// `timeoutMs` defaults to 0 (no bound) since streaming responses can
// legitimately last as long as the server keeps emitting events; supply
// a non-zero value to cap the wait.
//
// Returns the generated request_id (caller can use it with CancelStreaming).
[[nodiscard]] QString CallStreaming(
	const QString &method,
	QJsonObject params,
	const QString &eventNotificationMethod,
	NotificationHandler eventCallback,
	ResultCallback finalCallback = nullptr,
	int timeoutMs = 0);

// Send chat.cancel-style abort for a streaming request. The streaming
// callback chain is cleaned up when the final response arrives.
void CancelStreaming(const QString &requestId);

// Reattach to an existing server-side resumable job. Registers `eventCallback`
// for `eventNotificationMethod` notifications matching `requestId` (the ONGOING
// live events) and issues `chat.resume`, whose result — `{status, events:[...]}`
// — is delivered to `snapshotCallback` (the buffered catch-up to replay). The
// live listener is NOT dropped when the snapshot arrives; call
// `StopListening(requestId)` to drop it (on the final `done`, or on detach).
// `params` should carry `account_id`; `request_id` is set from `requestId`.
void ResumeStreaming(
	const QString &requestId,
	QJsonObject params,
	const QString &eventNotificationMethod,
	NotificationHandler eventCallback,
	ResultCallback snapshotCallback = nullptr,
	int timeoutMs = 0);

// Drop a streaming listener LOCALLY without telling the server to stop — the
// server-side job keeps running and buffering. Use when detaching on an
// account switch (vs CancelStreaming, which aborts the job).
void StopListening(const QString &requestId);

} // namespace Mimicry::Rpc
