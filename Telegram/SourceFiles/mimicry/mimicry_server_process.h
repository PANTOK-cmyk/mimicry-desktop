/*
This file is part of Mimicry,
a Telegram Desktop modification.

Owns the Python child process that runs the Mimicry agent server.
Spawns it at app startup, restarts on crash (capped), feeds stdout lines
into the RPC dispatcher, and shuts it down gracefully on app exit.
*/
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QObject>
#include <QtCore/QProcess>
#include <QtCore/QString>

namespace Mimicry {

class ServerProcess : public QObject {
public:
	[[nodiscard]] static ServerProcess &Instance();
	static void DestroyInstance();

	// Start the child process. Idempotent — no-op if already running.
	void start();

	// Graceful shutdown (system.shutdown RPC then wait, then kill).
	// If `graceful` is false, just kills immediately.
	void stop(bool graceful = true);

	[[nodiscard]] bool isRunning() const;

	// Write one newline-terminated line to the child's stdin.
	// Safe to call from the main thread; no-op if process isn't running.
	void writeLine(const QByteArray &line);

	// Notification signals — connect via Qt's signal/slot to react.
	// We intentionally avoid Q_OBJECT here to keep MOC out of this header;
	// callers register via the explicit setters below.
	using LineHandler = std::function<void(QByteArray)>;
	using ExitHandler = std::function<void(int exitCode)>;
	// WedgeHandler fires when the process has crashed too many times
	// in the restart window and we've stopped retrying. UI consumers
	// (sidebar) surface a banner with a manual retry button that calls
	// resetRestartCap() + start().
	using WedgeHandler = std::function<void()>;

	void setLineHandler(LineHandler handler);
	void setExitHandler(ExitHandler handler);
	void setWedgeHandler(WedgeHandler handler);

	// Manual recovery hook for the UI banner. Resets the restart counter
	// so the next start() actually retries.
	void resetRestartCap();

private:
	ServerProcess();
	~ServerProcess() override;

	[[nodiscard]] static QString findPythonExecutable();
	[[nodiscard]] static QString findServerEntryPath();
	[[nodiscard]] static QString findServerWorkingDir();

	void onStdoutReady();
	void onStderrReady();
	void onProcessFinished(int exitCode, QProcess::ExitStatus status);
	void onProcessError(QProcess::ProcessError err);
	void scheduleRestart();

	QProcess *_process = nullptr;
	QByteArray _stdoutBuffer;
	int _restartCount = 0;
	qint64 _restartWindowStart = 0;
	bool _shutdownRequested = false;
	bool _wedged = false;
	LineHandler _lineHandler;
	ExitHandler _exitHandler;
	WedgeHandler _wedgeHandler;
};

} // namespace Mimicry
