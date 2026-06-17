/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#include "mimicry/mimicry_server_process.h"

#include "logs.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QProcessEnvironment>
#include <QtCore/QStandardPaths>
#include <QtCore/QTimer>

namespace Mimicry {
namespace {

constexpr int kMaxRestarts = 3;        // restarts within window
constexpr int kRestartWindowSec = 60;  // sliding window for restart cap
constexpr int kGracefulShutdownMs = 5000;
// Defensive: if the child ever spits more than this without a newline,
// something is very wrong (RPC payloads are small JSON). Drop the buffer
// and force a restart instead of growing it unbounded.
constexpr int kStdoutBufferMaxBytes = 64 * 1024 * 1024;  // 64 MiB
// Stream events (thought / response tokens) arrive as bursts of newline-
// delimited notifications. Draining a whole burst in one synchronous pass
// starves Qt's paint loop: the streaming bubbles update their text
// internally but never repaint until the burst ends — the "thought streams
// a few words then goes invisible until I collapse/expand" bug. We dispatch
// at most this many lines per event-loop turn, then yield so the repaints
// they scheduled actually run, and resume on the next turn.
constexpr int kMaxStdoutLinesPerSlice = 8;

ServerProcess *_instance = nullptr;

[[nodiscard]] QString joinPath(const QString &base, const QString &rel) {
	return QDir::cleanPath(base + u"/"_q + rel);
}

[[nodiscard]] bool fileExecutable(const QString &path) {
	const auto info = QFileInfo(path);
	return info.exists() && info.isFile();
}

} // namespace

ServerProcess &ServerProcess::Instance() {
	if (!_instance) {
		_instance = new ServerProcess();
	}
	return *_instance;
}

void ServerProcess::DestroyInstance() {
	if (_instance) {
		_instance->stop(/*graceful=*/false);
		delete _instance;
		_instance = nullptr;
	}
}

ServerProcess::ServerProcess()
: _process(new QProcess(this)) {
	_process->setProcessChannelMode(QProcess::SeparateChannels);

	QObject::connect(
		_process, &QProcess::readyReadStandardOutput,
		this, [this] { onStdoutReady(); });
	QObject::connect(
		_process, &QProcess::readyReadStandardError,
		this, [this] { onStderrReady(); });
	QObject::connect(
		_process,
		QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
		this,
		[this](int code, QProcess::ExitStatus status) {
			onProcessFinished(code, status);
		});
	QObject::connect(
		_process, &QProcess::errorOccurred,
		this, [this](QProcess::ProcessError err) { onProcessError(err); });
}

ServerProcess::~ServerProcess() {
	stop(/*graceful=*/false);
}

QString ServerProcess::findPythonExecutable() {
	// 1. Explicit override.
	const auto envOverride = QProcessEnvironment::systemEnvironment()
		.value(u"MIMICRY_PY"_q);
	if (!envOverride.isEmpty() && fileExecutable(envOverride)) {
		return envOverride;
	}

	// 2. Walk up from the application binary looking for a sibling
	// mimicry_server/venv (or .venv) directory. Tries 4 levels of nesting.
	const auto appDir = QCoreApplication::applicationDirPath();
	auto current = QDir(appDir);
	for (int i = 0; i < 5; ++i) {
		const auto base = current.absolutePath();
#ifdef Q_OS_WIN
		const QStringList candidates = {
			joinPath(base, u"mimicry_server/venv/Scripts/python.exe"_q),
			joinPath(base, u"mimicry_server/.venv/Scripts/python.exe"_q),
			joinPath(base, u"runtime/python.exe"_q),
		};
#else
		const QStringList candidates = {
			joinPath(base, u"mimicry_server/venv/bin/python"_q),
			joinPath(base, u"mimicry_server/.venv/bin/python"_q),
			joinPath(base, u"runtime/bin/python"_q),
		};
#endif
		for (const auto &c : candidates) {
			if (fileExecutable(c)) {
				return c;
			}
		}
		if (!current.cdUp()) break;
	}

	// 3. Fall back to system PATH.
#ifdef Q_OS_WIN
	return u"python.exe"_q;
#else
	return u"python3"_q;
#endif
}

QString ServerProcess::findServerEntryPath() {
	const auto envOverride = QProcessEnvironment::systemEnvironment()
		.value(u"MIMICRY_SERVER_ENTRY"_q);
	if (!envOverride.isEmpty() && QFileInfo::exists(envOverride)) {
		return envOverride;
	}
	const auto appDir = QCoreApplication::applicationDirPath();
	auto current = QDir(appDir);
	for (int i = 0; i < 5; ++i) {
		const auto candidate = joinPath(current.absolutePath(), u"mimicry_server/main.py"_q);
		if (QFileInfo::exists(candidate)) {
			return candidate;
		}
		if (!current.cdUp()) break;
	}
	return QString();
}

QString ServerProcess::findServerWorkingDir() {
	const auto entry = findServerEntryPath();
	if (entry.isEmpty()) return QString();
	return QFileInfo(entry).absolutePath();
}

void ServerProcess::start() {
	if (isRunning()) return;
	if (_wedged) {
		LOG(("Mimicry server: start() ignored — restart cap reached, awaiting manual recovery"));
		return;
	}
	_shutdownRequested = false;

	const auto python = findPythonExecutable();
	const auto entry = findServerEntryPath();
	const auto cwd = findServerWorkingDir();

	if (entry.isEmpty()) {
		LOG(("Mimicry server: cannot locate mimicry_server/main.py — "
			"set MIMICRY_SERVER_ENTRY env var or place mimicry_server/ next to the binary"));
		return;
	}

	_process->setProgram(python);
	_process->setArguments({ entry });
	if (!cwd.isEmpty()) {
		_process->setWorkingDirectory(cwd);
	}

	// Inherit environment but ensure stdio uses utf-8 (otherwise Python
	// can transcode our JSON-RPC payload on Windows).
	auto env = QProcessEnvironment::systemEnvironment();
	env.insert(u"PYTHONIOENCODING"_q, u"utf-8"_q);
	env.insert(u"PYTHONUNBUFFERED"_q, u"1"_q);
	_process->setProcessEnvironment(env);

	LOG(("Mimicry server: spawning %1 %2 (cwd=%3)")
		.arg(python).arg(entry).arg(cwd));
	// Async start: don't block the UI thread on Python interpreter
	// boot (FAISS + numpy + openai imports can take seconds on a cold
	// disk). RPC calls issued before the process is ready will fail
	// with `server_exited` until the dispatcher comes up; the very
	// first call after spawn typically lands milliseconds after
	// Python's reader thread starts.
	_process->start();
}

void ServerProcess::stop(bool graceful) {
	_shutdownRequested = true;
	if (!_process || _process->state() == QProcess::NotRunning) {
		return;
	}
	if (graceful) {
		// Best-effort graceful exit: close stdin to deliver EOF; the dispatcher
		// shuts down on EOF. Wait briefly, then kill if still alive.
		_process->closeWriteChannel();
		if (_process->waitForFinished(kGracefulShutdownMs)) {
			return;
		}
	}
	LOG(("Mimicry server: killing child process"));
	_process->kill();
	_process->waitForFinished(2000);
}

bool ServerProcess::isRunning() const {
	return _process && _process->state() == QProcess::Running;
}

void ServerProcess::writeLine(const QByteArray &line) {
	if (!isRunning()) return;
	auto payload = line;
	if (!payload.endsWith('\n')) payload.append('\n');
	_process->write(payload);
}

void ServerProcess::setLineHandler(LineHandler handler) {
	_lineHandler = std::move(handler);
}

void ServerProcess::setExitHandler(ExitHandler handler) {
	_exitHandler = std::move(handler);
}

void ServerProcess::setWedgeHandler(WedgeHandler handler) {
	_wedgeHandler = std::move(handler);
	if (handler && _wedged) {
		// Arrived after we already wedged — fire immediately so the UI
		// catches up.
		_wedgeHandler();
	}
}

void ServerProcess::resetRestartCap() {
	_wedged = false;
	_restartCount = 0;
	_restartWindowStart = 0;
}

void ServerProcess::onStdoutReady() {
	_stdoutBuffer.append(_process->readAllStandardOutput());
	int processed = 0;
	for (;;) {
		const auto nl = _stdoutBuffer.indexOf('\n');
		if (nl < 0) break;
		auto line = _stdoutBuffer.left(nl);
		_stdoutBuffer.remove(0, nl + 1);
		if (line.endsWith('\r')) line.chop(1);
		if (line.isEmpty()) continue;
		if (_lineHandler) _lineHandler(line);
		if (++processed >= kMaxStdoutLinesPerSlice
			&& _stdoutBuffer.indexOf('\n') >= 0) {
			// Slice boundary: hand control back to the event loop so the
			// paints queued by the lines we just dispatched run now,
			// then resume draining on the next turn. `this` as the
			// context object means the timer is cancelled automatically
			// if the process object is destroyed first.
			QTimer::singleShot(0, this, [this] { onStdoutReady(); });
			return;
		}
	}
	// Defensive bound: a runaway child that streams without newlines could
	// otherwise OOM the client. Drop and restart the process if the buffer
	// crosses the cap. The dispatcher will log + surface server_exited.
	if (_stdoutBuffer.size() > kStdoutBufferMaxBytes) {
		LOG(("Mimicry server: stdout buffer exceeded %1 bytes without a "
			"newline, killing child to recover")
			.arg(kStdoutBufferMaxBytes));
		_stdoutBuffer.clear();
		_process->kill();
	}
}

void ServerProcess::onStderrReady() {
	const auto blob = _process->readAllStandardError();
	if (blob.isEmpty()) return;
	// Forward to Telegram's logger, one line at a time.
	const auto lines = QString::fromUtf8(blob).split(QChar('\n'));
	for (const auto &raw : lines) {
		const auto line = raw.trimmed();
		if (!line.isEmpty()) {
			LOG(("Mimicry server: %1").arg(line));
		}
	}
}

void ServerProcess::onProcessFinished(int exitCode, QProcess::ExitStatus status) {
	LOG(("Mimicry server: child exited (code=%1, status=%2)")
		.arg(exitCode).arg(int(status)));
	if (_exitHandler) _exitHandler(exitCode);
	if (_shutdownRequested) return;
	scheduleRestart();
}

void ServerProcess::onProcessError(QProcess::ProcessError err) {
	LOG(("Mimicry server: process error %1: %2")
		.arg(int(err)).arg(_process->errorString()));
}

void ServerProcess::scheduleRestart() {
	const auto now = QDateTime::currentSecsSinceEpoch();
	if (now - _restartWindowStart > kRestartWindowSec) {
		_restartWindowStart = now;
		_restartCount = 0;
	}
	if (_restartCount >= kMaxRestarts) {
		LOG(("Mimicry server: restart cap reached, giving up until manual recovery"));
		_wedged = true;
		if (_wedgeHandler) {
			_wedgeHandler();
		}
		return;
	}
	++_restartCount;
	LOG(("Mimicry server: restarting in 1s (%1/%2 in %3s window)")
		.arg(_restartCount).arg(kMaxRestarts).arg(kRestartWindowSec));
	QTimer::singleShot(1000, this, [this] { start(); });
}

} // namespace Mimicry
