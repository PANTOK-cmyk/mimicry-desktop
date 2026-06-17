/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#include "mimicry/mimicry_sidebar.h"
#include "mimicry/mimicry_chat_storage.h"
#include "base/platform/base_platform_info.h"
#include "mimicry/mimicry_context.h"
#include "mimicry/mimicry_sync.h"

#include "data/data_session.h"
#include "data/data_peer.h"
#include "data/data_folder.h"
#include "dialogs/dialogs_main_list.h"
#include "base/call_delayed.h"
#include "crl/crl_time.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "history/history_widget.h"
#include "history/history.h"
#include "mainwidget.h"
#include "window/window_session_controller.h"
#include "data/data_peer.h"
#include "data/data_user.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "main/main_session.h"
#include "ui/toast/toast.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/buttons.h"
#include "ui/abstract_button.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/scroll_area.h"
#include "ui/widgets/popup_menu.h"
#include "ui/boxes/confirm_box.h"
#include "styles/style_layers.h"
#include "ui/painter.h"
#include "ui/qt_object_factory.h"
#include "lang/lang_keys.h"
#include "styles/style_widgets.h"
#include "styles/style_window.h"
#include "styles/style_info.h"
#include "styles/style_boxes.h"
#include "styles/style_chat_helpers.h"
#include "styles/style_mimicry.h"
#include "ui/chat/chat_theme.h"
#include "window/themes/window_theme.h"
#include "ui/round_rect.h"

#include "mimicry/mimicry_rpc.h"
#include "mimicry/mimicry_server_process.h"
#include "mimicry/mimicry_config.h"
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonArray>
#include <QtCore/QUrl>
#include <QtCore/QFile>
#include "ui/widgets/menu/menu.h"
#include "ui/widgets/menu/menu_item_base.h"
#include "ui/widgets/checkbox.h"
#include "ui/qt_object_factory.h"

#include <QDateTime>
#include <QCoreApplication>
#include <QApplication>
#include <QTextEdit>
#include <QEvent>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QResizeEvent>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QUuid>

#include <algorithm>
#include <functional>

namespace Mimicry {

class StickyPromptBox : public Ui::RpWidget {
public:
	StickyPromptBox(QWidget *parent) : RpWidget(parent) {}

protected:
	void paintEvent(QPaintEvent *e) override {
		Painter p(this);
		p.fillRect(rect(), st::windowBg);
		auto border = st::windowFg->c;
		border.setAlphaF(0.3);
		p.setPen(QPen(border, 1));
		p.setBrush(Qt::NoBrush);
		p.drawRect(rect().adjusted(0, 0, -1, -1));
	}
};

class CardWidget : public Ui::AbstractButton {
public:
	CardWidget(QWidget *parent, QWidget *scrollViewport)
	: AbstractButton(parent), _scrollViewport(scrollViewport) {}

protected:
	void wheelEvent(QWheelEvent *e) override {
		if (_scrollViewport) QCoreApplication::sendEvent(_scrollViewport, e);
	}

private:
	QWidget *_scrollViewport = nullptr;
};

namespace {

constexpr auto kBottomRowHeight = 28;
constexpr auto kPadding = 8;
constexpr auto kMsgSpacing = 4;
constexpr auto kMsgPadding = 6;
// User-card → AI-content vertical gap. Per the May-7 spec ("more
// space between card and ai response (1.4)") we widen the
// transition immediately after a user message by ~3.5× the
// regular `kMsgSpacing`, so the per-turn outer frame can sit
// visibly inset in the gap (top edge ≈ middle of the gap above
// the AI content). 14 px gives ~7 px of breathing room on each
// side of the frame edge, which reads as a clear separator on
// the screen without making the conversation feel airy.
constexpr auto kUserToAiSpacing = 14;
// Vertical separation between consecutive items inside an exploration
// wrapper (thought ↔ grep, grep ↔ thought, etc.). The default
// kMsgSpacing of 4 was too tight: a "Thought for X.Xs" bubble and the
// "grepped 'foo' in bar." line below it ran together visually. 12 px
// keeps the wrapper compact while making each inner step distinct.
constexpr auto kExplorationInnerSpacing = 12;
constexpr auto kBubbleRadius = 8;
constexpr auto kScrollStepSize = 50;
constexpr auto kTextWidthFactor = 0.93;
constexpr auto kUserCardMaxLines = 4;
constexpr auto kActionCollapsedMaxLines = 6;
constexpr auto kUserCardBorderWidth = 1.5;


Sidebar *s_activeSidebar = nullptr;

// Close chat panel while resizing before width hits 0 (splitter often never reports 0 mid-drag).
constexpr auto kPanelCloseSidebarWidth = 48;

bool hasChildOfType(QWidget *parent, const char *className) {
	for (auto *child : parent->children()) {
		if (child->inherits(className)) return true;
	}
	return false;
}

QWidget *findChildByClass(QWidget *parent, const char *className, const QString &name = {}) {
	for (auto *child : parent->children()) {
		if (child->inherits(className)) {
			auto *w = static_cast<QWidget*>(child);
			if (name.isEmpty() || w->objectName() == name) return w;
		}
	}
	return nullptr;
}

QList<QWidget*> findChildrenByClass(QWidget *parent, const char *className, const QString &name = {}) {
	QList<QWidget*> result;
	for (auto *child : parent->children()) {
		if (child->inherits(className)) {
			auto *w = static_cast<QWidget*>(child);
			if (name.isEmpty() || w->objectName() == name) result.append(w);
		}
	}
	return result;
}

[[nodiscard]] QString ExtractJsonStringValue(
		const QString &json,
		const QString &key) {
	const auto pattern = u"\"%1\""_q.arg(key);
	const auto keyPos = json.indexOf(pattern);
	if (keyPos < 0) return {};

	const auto colonPos = json.indexOf(u':', keyPos + pattern.length());
	if (colonPos < 0) return {};

	const auto openQuote = json.indexOf(u'"', colonPos + 1);
	if (openQuote < 0) return {};

	int closeQuote = -1;
	for (int i = openQuote + 1; i < json.length(); ++i) {
		if (json[i] == u'\\') { ++i; continue; }
		if (json[i] == u'"') { closeQuote = i; break; }
	}

	auto raw = (closeQuote < 0)
		? json.mid(openQuote + 1)
		: json.mid(openQuote + 1, closeQuote - openQuote - 1);
	raw.replace(u"\\n"_q, u"\n"_q);
	raw.replace(u"\\\""_q, u"\""_q);
	return raw;
}

} // namespace

Sidebar::Sidebar(QWidget *parent, HistoryWidget *historyWidget)
: RpWidget(parent)
, _historyWidget(historyWidget) {
	s_activeSidebar = this;
	_thinkingTimer.setCallback([=] {
		if (!_thinkingLabel) return;
		_thinkingDots = (_thinkingDots % 3) + 1;
		// Pre-first-event phase = talking to the local server. Labelled
		// distinctly from "planning next moves" so the connection wait and
		// the agent's planning read as separate stages.
		_thinkingLabel->setText(
			u"establishing connection"_q + QString(_thinkingDots, QChar(u'.')));
		_thinkingLabel->resizeToWidth(availableTextWidth());
	});
	setAttribute(Qt::WA_TranslucentBackground);
	loadSettings();
	setupUI();

	// Bind this sidebar to its OWN Telegram account before touching any
	// account-scoped storage. SetActiveAccount tells the server (fires
	// session.set_active_account) and sets the global; ChatStorage::SetAccount
	// binds the *client* chat dir + key to this account specifically, so a
	// later drift of the global active account (background sync of another
	// account) can never misdirect our saves into the wrong folder.
	if (_historyWidget) {
		_accountId = qint64(
			_historyWidget->controller()->session().uniqueId());
		Context::SetActiveAccount(_accountId);
		ChatStorage::SetAccount(_accountId);
	}

	_chatIndex = ChatStorage::LoadIndex();
	for (const auto &m : _chatIndex) {
		if (m.jobStatus != 0) {
			_chatJobStatuses[m.id] = static_cast<ChatJobStatus>(m.jobStatus);
		}
	}
	updateBadge();
	if (_chatIndex.isEmpty()) {
		const auto id = ChatStorage::CreateChat(u"New chat"_q);
		ChatMeta meta;
		meta.id = id;
		meta.name = u"New chat"_q;
		meta.createdAt = QDateTime::currentSecsSinceEpoch();
		meta.lastOpened = meta.createdAt;
		_chatIndex.append(meta);
		ChatStorage::SaveIndex(_chatIndex);
		_currentChatId = id;
		_chatNameLabel->setText(u"New chat"_q);
	} else {
		int bestIdx = 0;
		for (int i = 1; i < _chatIndex.size(); ++i) {
			if (_chatIndex[i].lastOpened > _chatIndex[bestIdx].lastOpened) {
				bestIdx = i;
			}
		}
		_currentChatId = _chatIndex[bestIdx].id;
		const auto chatName = _chatIndex[bestIdx].name.isEmpty() ? u"New chat"_q : _chatIndex[bestIdx].name;
		_chatNameLabel->setText(chatName);
	}

	// Defer log population until after the first layout so widgets
	// get correct widths. Without this, bubbles are created at width 0.
	base::call_delayed(0, this, [=] {
		const auto loadT0 = QDateTime::currentMSecsSinceEpoch();
		const auto data = ChatStorage::LoadChat(_currentChatId);
		const auto loadT1 = QDateTime::currentMSecsSinceEpoch();
		if (data.log.isEmpty()) {
			appendToLog(u"system"_q, u"New conversation started."_q);
		} else {
			for (const auto &p : data.log) {
				if (!p.second.isEmpty()) {
					appendToLog(p.first, p.second);
				}
			}
			_replayActiveWrapperIdx = -1;
			if (!data.contextLog.isEmpty()) {
				_contextLog = data.contextLog;
				_lastJobStartIdx = data.lastJobStartIdx;
			}
			// Settle the whole replayed log from _displayLog (the source of
			// truth) in one pass. The per-entry replay above places everything
			// incrementally and NEVER re-derives positions, so wrappers and pool
			// entries drift out of step (the reload mash-up — explorations and
			// communicates swapping) and the per-turn frames get sized from a
			// mid-replay state (the random/massive outer frame). rebuildCumulativeY
			// re-derives every position from _displayLog, interleaving wrappers
			// correctly; updatePool repositions the pool; recountSpacer re-lays
			// the turn frames at the final geometry.
			// Re-measure at the (now-correct) column width before deriving
			// positions — replay-time heights can be off if the width wasn't
			// settled yet, which left the per-turn frame too tall on reopen.
			remeasureAllEntries();
			updatePool();
			recountSpacer();
		}
		if (!data.contextUsage.isEmpty()) {
			_ctxReal = true;
			_ctxUsed = qint64(data.contextUsage[u"used"_q].toDouble());
			_ctxBreakdown = data.contextUsage[u"breakdown"_q].toArray();
		}
		refreshContextEstimate();
		LOG(("Mimicry SW: deferred-load loglen=%1 loadMs=%2 buildMs=%3")
			.arg(data.log.size())
			.arg(loadT1 - loadT0)
			.arg(QDateTime::currentMSecsSinceEpoch() - loadT1));
		_userWasAtBottom = true;
		scheduleScrollToBottom(true);
		if (data.pendingAction.has_value()) {
			_loading = true;
			toggleStopMode(true);
			if (actionAutoMode()) {
				appendThinkingBubble();
				sendChatRequestStream(u"ACTION_AUTO_VERIFY"_q,
					[=](const QString &) {},
					[=](const QString &) {},
					[=] {});
			}
		}
		// Account-switch resume: a turn still in flight when this account's
		// sidebar was last torn down kept running server-side. Reattach and
		// replay its buffer so the answer finishes in view instead of looking
		// cancelled. Safe on cold start: chat.resume returns "unknown" for a
		// reaped/dead job and finalizes cleanly.
		if (!data.inFlightRequestId.isEmpty() && !_loading) {
			resumeForegroundJob(data.inFlightRequestId);
		}
		_messageQueue = data.queuedMessages;
		updateQueueLabel();
		if (!_loading && !_messageQueue.isEmpty()) {
			processQueue();
		}
	});

	if (auto w = window()) {
		w->installEventFilter(this);
	}
	if (auto p = parentWidget()) {
		p->installEventFilter(this);
	}

	_chatOpenDelayTimer.setCallback([=] {
		performBackgroundRedraw();
		_chatOpenRedrawsLeft = 9;
		_chatOpenRedrawTimer.callOnce(100);
	});

	_chatOpenRedrawTimer.setCallback([=] {
		performBackgroundRedraw();
		if (--_chatOpenRedrawsLeft > 0) {
			_chatOpenRedrawTimer.callOnce(100);
		}
	});

	if (_historyWidget) {
		_historyWidget->controller()->activeChatValue(
		) | rpl::to_empty | rpl::on_next([=] {
			updateLayout();
			update();
			// The open Telegram chat changed → its Perception differs, so
			// re-preview the context base for the meter.
			scheduleContextPreview();
			_chatOpenRedrawTimer.cancel();
			_chatOpenRedrawsLeft = 10;
			_chatOpenDelayTimer.callOnce(200);

			if (_historyWidget->history()) {
				const auto session = &_historyWidget->controller()->session();
				base::call_delayed(1500, this, [session, weakThis = QPointer<Sidebar>(this)] {
					if (!weakThis) {
						return;
					}
					Mimicry::Sync::NotifyColdStartTrigger(session, [=](bool pingOk) {
						if (pingOk || !weakThis) {
							return;
						}
						Ui::Toast::Show(weakThis.data()->window(), Ui::Toast::Config{
							.text = tr::lng_mimicry_rag_server_unreachable(tr::now),
							.duration = 5 * crl::time(1000),
						});
					});
				});
			}
		}, lifetime());
	}

	Window::Theme::IsNightModeValue(
	) | rpl::on_next([=] {
		updateMimicryThemeColors();
		update();
	}, lifetime());
}

Sidebar::~Sidebar() {
	if (s_activeSidebar == this) s_activeSidebar = nullptr;
	// Re-bind storage to OUR account before saving: a newer sidebar (account
	// switch) or a background sync may have moved the active/bound account
	// since construction. Saves here are synchronous, so no drift mid-write.
	if (_accountId > 0) ChatStorage::SetAccount(_accountId);
	const auto swSaveT0 = QDateTime::currentMSecsSinceEpoch();
	saveCurrentChat();
	ChatStorage::SaveIndex(_chatIndex);
	LOG(("Mimicry SW: ~Sidebar acc=%1 stream=%2 saveMs=%3")
		.arg(_accountId)
		.arg(_streamRequestId.isEmpty() ? QString("none") : _streamRequestId)
		.arg(QDateTime::currentMSecsSinceEpoch() - swSaveT0));
	if (!_streamRequestId.isEmpty()) {
		// Detach, don't cancel — the server keeps the job running so it can be
		// resumed when this chat is reopened (e.g. after an account switch).
		Mimicry::Rpc::StopListening(_streamRequestId);
		_streamRequestId.clear();
	}

	for (auto it = _backgroundJobs.begin(); it != _backgroundJobs.end(); ++it) {
		auto &job = it.value();
		if (!job->streamingThought.isEmpty()) {
			const auto elapsed = job->thoughtStartMs
				? (QDateTime::currentMSecsSinceEpoch() - job->thoughtStartMs) / 1000.0
				: 0.0;
			const auto secStr = QString::number(elapsed, 'f', 1);
			const auto entry = secStr + u"|"_q + job->streamingThought;
			job->displayLog.append({u"thought"_q, entry});
			job->contextLog.append({u"thought"_q, entry});
		}
		if (!job->streamingResponse.isEmpty()) {
			job->displayLog.append({u"assistant"_q, job->streamingResponse});
			job->contextLog.append({u"assistant"_q, job->streamingResponse});
		}
		saveBackgroundJob(job);
		if (!job->streamRequestId.isEmpty()) {
			Mimicry::Rpc::CancelStreaming(job->streamRequestId);
			job->streamRequestId.clear();
		}
	}
	_backgroundJobs.clear();
}

void Sidebar::performBackgroundRedraw() {
	if (_historyWidget) {
		if (const auto theme = _historyWidget->controller()->currentChatTheme()) {
			theme->setBackground(Ui::ChatThemeBackground(theme->background()));
		}
	}
	if (const auto parent = parentWidget()) {
		parent->update();
	}
	update();
}

void Sidebar::saveSettings() {
	Core::App().settings().setMimicryModel(_selectedModel);
	Core::App().settings().setMimicryModelId(_selectedModelId);
	Core::App().saveSettingsDelayed();
}

void Sidebar::loadSettings() {
	const auto model = Core::App().settings().mimicryModel();
	const auto modelId = Core::App().settings().mimicryModelId();
	if (!model.isEmpty()) _selectedModel = model;
	if (!modelId.isEmpty()) _selectedModelId = modelId;
}

bool Sidebar::actionAutoMode() const {
	return Core::App().settings().mimicryAutoMode();
}

void Sidebar::RefreshAutoModeLabels() {
	if (s_activeSidebar) {
		s_activeSidebar->updatePool();
	}
}

QString Sidebar::currentChatName() const {
	if (_historyWidget && _historyWidget->history()) {
		return Context::peerName(_historyWidget->history());
	}
	return QString();
}

uint64 Sidebar::currentChatId() const {
	if (_historyWidget && _historyWidget->history()) {
		return _historyWidget->history()->peer->id.value;
	}
	return 0;
}

QString Sidebar::currentUserName() const {
	// The account owner is always known — it's this sidebar's own session — so
	// it must NOT be gated on a chat being open. The old `->history()` guard
	// left the user nameless whenever no chat was on screen (the empty
	// PERCEPTION name). The controller's session is this sidebar's account (the
	// ctor derives _accountId from exactly it). Same @username-else-name rule
	// the chat identity uses so the owner isn't shown differently from contacts.
	if (!_historyWidget) return QString();
	const auto self = _historyWidget->controller()->session().user();
	const auto uname = self->username();
	return uname.isEmpty() ? self->name() : (u"@"_q + uname);
}

QString Sidebar::currentUserDisplay() const {
	// Richer than the bare identity: the display name AND the @username when
	// both exist, so PERCEPTION can introduce the user the way Telegram knows
	// them rather than as a lone handle.
	if (!_historyWidget) return QString();
	const auto self = _historyWidget->controller()->session().user();
	const auto name = self->name();
	const auto uname = self->username();
	if (!uname.isEmpty() && !name.isEmpty()) {
		return name + u" (@"_q + uname + u")"_q;
	}
	if (!uname.isEmpty()) {
		return u"@"_q + uname;
	}
	return name;
}

void Sidebar::setupUI() {
	// Sidebar can take keyboard focus so the drag-select Ctrl+C
	// reaches our `keyPressEvent`. Without a focus policy set, the
	// widget would never become focused even when we explicitly call
	// `setFocus()` from the press handler.
	setFocusPolicy(Qt::ClickFocus);
	_headerOverlay.create(this);
	_headerOverlay->paintRequest() | rpl::on_next([=](QRect) {
		Painter p(_headerOverlay.data());
		const auto w = _headerOverlay->width();
		p.fillRect(0, 0, w, st::topBarHeight, st::topBarBg);
		p.fillRect(0, st::topBarHeight - st::lineWidth, w, st::lineWidth, st::shadowFg);
	}, _headerOverlay->lifetime());
	_headerOverlay->show();

	_chatNameLabel.create(_headerOverlay.data(), u"New chat"_q, st::mimicryTitle);
	_chatNameLabel->show();
	_chatNameLabel->setCursor(Qt::PointingHandCursor);
	_chatNameLabel->setAttribute(Qt::WA_TransparentForMouseEvents, false);
	_chatNameLabel->events() | rpl::filter([](not_null<QEvent*> e) {
		return e->type() == QEvent::MouseButtonPress;
	}) | rpl::on_next([=](not_null<QEvent*> e) {
		const auto me = static_cast<QMouseEvent*>(e.get());
		if (me->button() == Qt::LeftButton && !_currentChatId.isEmpty()) {
			startRenamingChat(_currentChatId);
		}
	}, _chatNameLabel->lifetime());

	_menuButton.create(_headerOverlay.data(), st::mimicryMenuButton);
	_menuButton->show();
	_menuButton->setClickedCallback([=] { togglePanel(); });

	_badgeOverlay = Ui::CreateChild<Ui::RpWidget>(_headerOverlay.data());
	const auto badgeSz = st::mimicryBadgeSize;
	_badgeOverlay->resize(badgeSz, badgeSz);
	_badgeOverlay->setAttribute(Qt::WA_TransparentForMouseEvents);
	_badgeOverlay->paintRequest() | rpl::on_next([=](QRect) {
		if (_badgeCount == 0) return;
		Painter p(_badgeOverlay);
		p.setRenderHint(QPainter::Antialiasing);
		p.setPen(Qt::NoPen);
		p.setBrush(_badgeHasError
			? st::mimicryBadgeRedBg
			: _badgeHasHitl
				? st::mimicryBadgeYellowBg
				: st::mimicryBadgeGreenBg);
		p.drawEllipse(_badgeOverlay->rect());
		p.setFont(st::mimicryBadgeFont);
		p.setPen(st::mimicryBadgeTextFg);
		p.drawText(_badgeOverlay->rect(), Qt::AlignCenter, QString::number(_badgeCount));
	}, _badgeOverlay->lifetime());
	_badgeOverlay->hide();

	_scroll.create(this, st::defaultScrollArea);
	_scroll->show();
	_scroll->setWidgetResizable(false);
	_logInner = _scroll->setOwnedWidget(object_ptr<Ui::RpWidget>(this));
	_logInner->show();
	_logHeight = 0;
	// Mouse tracking + event filter on `_logInner` and the scroll
	// viewport so MouseMove events fire even when no button is held
	// and even when the cursor is over the gap between bubbles.
	// This drives the per-turn frame hover state machine.
	_logInner->setMouseTracking(true);
	_logInner->installEventFilter(this);
	if (_scroll->viewport()) {
		_scroll->viewport()->setMouseTracking(true);
		_scroll->viewport()->installEventFilter(this);
	}
	// Permanent qApp event filter for hover tracking. The previous
	// approach installed it lazily during a selection drag or while
	// the inline editor was open and removed it on cleanup, which
	// left a dead zone whenever the cursor exited the frame from the
	// bottom edge straight into the input panel — no widget under
	// our filter saw the move and the per-turn hover state stayed
	// stuck. Installing it once here gives us continuous coverage of
	// every mouse movement application-wide. The cost is negligible
	// because the filter early-returns for non-mouse events. The
	// install is idempotent (Qt deduplicates the same filter on the
	// same target), so the inline-editor / selection paths can keep
	// calling installEventFilter without harm; we no longer remove
	// the filter on their cleanup.
	QCoreApplication::instance()->installEventFilter(this);
	// Defensive Leave hook for the case where the cursor exits the
	// application entirely without delivering a final MouseMove —
	// some Linux compositors do that. `RpWidget::leaveEvent` is
	// `final`, so we observe via the rpl `events()` producer.
	events() | rpl::on_next([this](not_null<QEvent*> e) {
		if (e->type() == QEvent::Leave) clearAllTurnHover();
	}, lifetime());
	// Hover-state polling, see header comment for the rationale.
	// Re-checks every 80 ms while a turn is hovered and self-stops
	// otherwise. 80 ms is fast enough that the user perceives the
	// frame as snappy and slow enough to be free in CPU terms.
	_turnHoverPollTimer.setCallback([this] {
		if (_aiTurns.empty()) {
			_turnHoverPollTimer.cancel();
			return;
		}
		updateTurnHover(QCursor::pos());
		bool anyHovered = false;
		for (const auto &turn : _aiTurns) {
			if (turn.hovered) { anyHovered = true; break; }
		}
		if (!anyHovered) _turnHoverPollTimer.cancel();
	});

	_ctxPreviewTimer.setCallback([this] { requestContextPreview(); });

	_input.create(this, st::mimicryInput, Ui::InputField::Mode::MultiLine, rpl::single(u"Ask AI..."_q));
	_input->show();
	_input->setSubmitSettings(Ui::InputField::SubmitSettings::Enter);
	_input->setMinHeight(st::mimicryInput.heightMin);
	_input->setMaxHeight(st::mimicryInputMaxHeight);
	_input->submits() | rpl::on_next([=](Qt::KeyboardModifiers) { onSend(); }, _input->lifetime());
	_input->heightChanges() | rpl::on_next([=] {
		base::call_delayed(0, this, [=] {
			updateLayout();
			_input->update();
			update();
		});
	}, _input->lifetime());

	_sendButton.create(this, st::mimicrySendIcon);
	_sendButton->show();
	_sendButton->setClickedCallback([=] {
		if (_loading && findActionPendingIndex() >= 0) {
			// HITL stop: one press both cancels the pending action AND stops
			// the live stream, with no follow-up turn. (Previously it only ran
			// declinePendingAction(), which fired a fresh ACTION_DECLINED
			// request — so the AI kept going — and never cancelled the stream.)
			_lastGenerationAborted = true;
			// Cancel the pending action FIRST, so the stream's async cancel
			// callback (which re-arms HITL-loading while a pending action still
			// exists) settles to idle instead of keeping the stop button on.
			_chatJobStatuses[_currentChatId] = ChatJobStatus::None;
			updateActionLogEntry(u"action_declined"_q);
			ChatStorage::ClearPendingAction(_currentChatId);
			updateBadge();
			// Stop the live stream and finalize whatever streamed so far.
			if (!_streamRequestId.isEmpty()) {
				Mimicry::Rpc::CancelStreaming(_streamRequestId);
				_streamRequestId.clear();
			}
			removeThinkingBubble();
			removeRoutingIndicator();
			removeDraftingIndicator();
			closeActiveExplorationOnError();
			if (_streamingThoughtBubble) {
				_logHeight = finalizeStreamingThought() + kMsgSpacing;
			}
			flushStreamingResponseToPool();
			_grepDotsTimer.cancel();
			_activeGreps.clear();
			_loading = false;
			toggleStopMode(false);
			updateLayout();
			recountSpacer();
			saveCurrentChat();
		} else if (_loading && _foregroundIsMirror) {
			// Stop in a panel-fork mirror: per spec, this unlinks
			// the fork from the parent's stream WITHOUT cancelling
			// the parent. The mirror finalises in place — whatever
			// it has streamed so far stays as the fork's last AI
			// turn, and the parent stream keeps going for everyone
			// else (including the parent chat itself).
			unlinkForegroundMirror();
			closeActiveExplorationOnError();
			if (_streamingThoughtBubble) {
				_logHeight = finalizeStreamingThought() + kMsgSpacing;
			}
			flushStreamingResponseToPool();
			_streamingThoughtTimer.cancel();
			_grepDotsTimer.cancel();
			_activeGreps.clear();
			_loading = false;
			toggleStopMode(false);
			saveCurrentChat();
		} else if (_loading && !_streamRequestId.isEmpty()) {
			// Stop-while-still-planning UX: if the user pressed Stop
			// before the AI emitted anything, treat the click as
			// "I changed my mind" and restore the last user message
			// into the input. This avoids stranding an empty turn
			// in the chat log. The cancel still goes to the server;
			// `_lastGenerationAborted = true` (flipped inside the
			// restore helper) gates any in-flight events from
			// dirtying the log before completion lands.
			const bool nothingYet = nothingGeneratedSinceLastUser();
			if (nothingYet && _lastSendWasResend) {
				removeThinkingBubble();
				removeRoutingIndicator();
				_lastGenerationAborted = true;
			} else if (nothingYet) {
				restoreLastUserMessageToInput();
			}
			Mimicry::Rpc::CancelStreaming(_streamRequestId);
			_streamRequestId.clear();
			if (nothingYet) {
				_loading = false;
				toggleStopMode(false);
				if (_lastSendWasResend) saveCurrentChat();
			}
		} else {
			onSend();
		}
	});

	_modelLabel.create(this, _selectedModel, st::mimicryModelLabel);
	_modelLabel->show();
	_modelLabel->setAttribute(Qt::WA_TransparentForMouseEvents, false);
	_modelLabel->installEventFilter(this);

	_modelArrow.create(this, st::mimicryModelArrow);
	_modelArrow->show();
	_modelArrow->setClickedCallback([=] { showModelMenu(); });

	_contextMeterLabel.create(this, QString(), st::mimicryContextMeter);
	_contextMeterLabel->hide();
	_contextMeterLabel->setAttribute(Qt::WA_TransparentForMouseEvents, true);

	// Context-fill ring: quiet track until usage arrives, click opens the
	// per-category breakdown panel.
	_contextRing = Ui::CreateChild<Ui::RpWidget>(this);
	_contextRing->resize(18, 18);
	_contextRing->setCursor(style::cur_pointer);
	_contextRing->show();
	_contextRing->paintRequest() | rpl::on_next([this](QRect) {
		auto p = QPainter(_contextRing);
		p.setRenderHint(QPainter::Antialiasing, true);
		const auto r = QRectF(_contextRing->rect()).adjusted(2.5, 2.5, -2.5, -2.5);
		auto trackColor = st::windowSubTextFg->c;
		trackColor.setAlphaF(0.35);
		auto track = QPen(trackColor);
		track.setWidthF(2.);
		p.setPen(track);
		p.setBrush(Qt::NoBrush);
		p.drawEllipse(r);
		if (_ctxLimit > 0 && _ctxUsed > 0) {
			const auto ratio = double(_ctxUsed) / double(_ctxLimit);
			const auto fill = (ratio < 0.) ? 0. : (ratio > 1.) ? 1. : ratio;
			// Quiet accent below 75%; from there a yellow-to-red ramp that
			// saturates at 95%.
			auto color = st::windowActiveTextFg->c;
			if (fill >= 0.75) {
				const auto t = std::min(1.0, (fill - 0.75) / 0.20);
				const auto yellow = QColor(0xf2, 0xa9, 0x33);
				const auto red = QColor(0xe5, 0x39, 0x35);
				color = QColor(
					int(yellow.red() + t * (red.red() - yellow.red())),
					int(yellow.green() + t * (red.green() - yellow.green())),
					int(yellow.blue() + t * (red.blue() - yellow.blue())));
			}
			auto arc = QPen(color);
			arc.setWidthF(2.);
			arc.setCapStyle(Qt::RoundCap);
			p.setPen(arc);
			p.drawArc(r.toRect(), 90 * 16, int(-fill * 360 * 16));
		}
	}, _contextRing->lifetime());
	_contextRing->events() | rpl::on_next([this](not_null<QEvent*> e) {
		if (e->type() == QEvent::MouseButtonPress) {
			hideRingTip();
			if (_usagePanel) {
				closeUsagePanel();
			} else {
				showUsagePanel();
			}
		} else if (e->type() == QEvent::Enter) {
			showRingTip();
		} else if (e->type() == QEvent::Leave) {
			hideRingTip();
		}
	}, _contextRing->lifetime());

	_errorBanner.create(this);
	_errorBanner->hide();
	_errorBanner->closeClicks() | rpl::on_next([=] {
		// Closing the banner doubles as "try again": when the Python child
		// has been restart-capped, this resets the cap and respawns it so
		// the user's next chat send finds a live server. Harmless when the
		// banner was up for an ordinary streaming error (resetRestartCap
		// only matters in the wedged state).
		Mimicry::ServerProcess::Instance().resetRestartCap();
		Mimicry::ServerProcess::Instance().start();
		_errorBanner->hide();
		updateLayout();
	}, _errorBanner->lifetime());

	// Surface the "Mimicry agent crashed too many times" state.
	Mimicry::ServerProcess::Instance().setWedgeHandler([this] {
		if (!_errorBanner) return;
		_errorBanner->show();
		_errorBanner->raise();
		updateLayout();
	});

	_stickyPromptBox = object_ptr<StickyPromptBox>(this);
	_stickyPromptBox->hide();
	{
		auto pal = _stickyPromptBox->palette();
		pal.setColor(QPalette::Window, st::windowBg->c);
		_stickyPromptBox->setPalette(pal);
	}
	_stickyPromptLabel.create(_stickyPromptBox.get(), QString(), st::mimicryLogUser);
	_stickyPromptLabel->show();

	_bottomSpacer = Ui::CreateChild<Ui::RpWidget>(_logInner);
	_bottomSpacer->resize(1, 0);
	_bottomSpacer->show();
	_bottomSpacer->lower();

	_queueCountLabel = Ui::CreateChild<Ui::FlatLabel>(this, QString(), st::mimicryLogSystem);
	_queueCountLabel->hide();

	_scroll->installEventFilter(this);
	_scroll->viewport()->installEventFilter(this);
	_logInner->installEventFilter(this);

	_scroll->scrolls() | rpl::on_next([=] {
		const int currentScroll = _scroll->scrollTop();
		const int maxScroll = _scroll->scrollTopMax();
		_userWasAtBottom = (currentScroll >= maxScroll - 50);

		const auto viewportH = _scroll->height();
		const auto scrollBottom = currentScroll + viewportH;
		const auto overscan = 3;
		auto first = qMax(0, findFirstVisible(currentScroll) - overscan);
		auto last = qMin(
			_logEntries.size() - 1,
			findFirstVisible(scrollBottom) + 1 + overscan);
		if (first == _lastPoolFirstIdx && last == _lastPoolLastIdx) {
			updateCardPositions();
		} else {
			updatePool();
		}
	}, lifetime());

	// Hidden measurement widgets for pixel-perfect height calculation
	_measureBubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
	_measureBubble->hide();
	_measureLabelAssistant = Ui::CreateChild<Ui::FlatLabel>(_measureBubble, QString(), st::mimicryLogAssistant);
	_measureLabelAssistant->hide();
	_measureLabelSystem = Ui::CreateChild<Ui::FlatLabel>(_measureBubble, QString(), st::mimicryLogSystem);
	_measureLabelSystem->hide();
	_measureLabelUser = Ui::CreateChild<Ui::FlatLabel>(_measureBubble, QString(), st::mimicryLogUser);
	_measureLabelUser->hide();
	_measureThoughtSummary = Ui::CreateChild<Ui::FlatLabel>(_measureBubble, QString(), st::mimicryLogThought);
	_measureThoughtSummary->hide();
	_measureThoughtContent = Ui::CreateChild<Ui::FlatLabel>(_measureBubble, QString(), st::mimicryLogThought);
	_measureThoughtContent->hide();

	_resizeDebounceTimer.setCallback(nullptr);

	updateLayout();
}

void Sidebar::resizeEvent(QResizeEvent *e) {
	RpWidget::resizeEvent(e);
	updateLayout();

	_lastFullRemeasureMs = crl::now();
	if (!_resizePending) {
		_resizePending = true;
		base::call_delayed(200, this, [=] {
			_performResizeCommit();
		});
	}
}

void Sidebar::mousePressEvent(QMouseEvent *e) {
	_pressedCardIndex = -1;
	if (e->button() == Qt::LeftButton) {
		for (int i = int(_userCards.size()) - 1; i >= 0; --i) {
			const auto &c = _userCards[i];
			if (!c.card || !c.card->isVisible()) continue;
			if (hasChildOfType(c.card, "Ui::InputField")) continue;
			if (c.card->geometry().contains(e->pos())) {
				_pressedCardIndex = i;
				e->accept();
				return;
			}
		}
	}
	RpWidget::mousePressEvent(e);
}

void Sidebar::mouseReleaseEvent(QMouseEvent *e) {
	if (e->button() == Qt::LeftButton && _pressedCardIndex >= 0) {
		const auto idx = _pressedCardIndex;
		_pressedCardIndex = -1;
		if (idx < int(_userCards.size())) {
			const auto &c = _userCards[idx];
			if (c.card && c.card->isVisible()
				&& c.card->geometry().contains(e->pos())) {
				if (c.onClick) c.onClick();
			}
		}
		e->accept();
		return;
	}
	RpWidget::mouseReleaseEvent(e);
}

void Sidebar::clearAllTurnHover() {
	// Defensive clear: when the cursor leaves the Sidebar entirely
	// (cross into the dialogs panel, history, the title bar, off
	// the window) we want every per-turn frame's hover state to
	// reset. The qApp filter usually handles this — but on Linux /
	// some compositors the cursor can leave the application without
	// generating a final MouseMove inside our process, leaving the
	// last hover state stuck. This is the belt-and-braces hook.
	for (auto &turn : _aiTurns) {
		if (!turn.hovered) continue;
		turn.hovered = false;
		if (turn.frame) turn.frame->update();
		if (turn.footerDots) turn.footerDots->hide();
		if (turn.footerTime) turn.footerTime->hide();
	}
}

void Sidebar::keyPressEvent(QKeyEvent *e) {
	// Ctrl+C while a cross-label selection is live → walk all
	// labels in visual order, take their TextSelection and join.
	if (e->matches(QKeySequence::Copy) && hasCrossLabelSelection()) {
		copyCrossLabelSelectionToClipboard();
		e->accept();
		return;
	}
	// Esc wipes the selection. Standard text-editor escape gesture.
	if (e->key() == Qt::Key_Escape && hasCrossLabelSelection()) {
		clearCrossLabelSelection();
		e->accept();
		return;
	}
	RpWidget::keyPressEvent(e);
}

void Sidebar::wheelEvent(QWheelEvent *e) {
	QCoreApplication::sendEvent(_scroll->viewport(), e);
}

void Sidebar::paintEvent(QPaintEvent *e) {
	Painter p(this);
	if (!p.isActive()) return;
	const auto w = width();
	const auto h = height();
	if (w <= 0 || h <= 0) return;

	const auto dark = Window::Theme::IsNightMode();
	const auto glassColor = dark
		? QColor(20, 35, 50, 160)
		: QColor(235, 242, 255, 90);
	p.fillRect(rect(), glassColor);

	p.fillRect(0, 0, st::lineWidth, h, st::shadowFg);

	if (!_inputBoxRect.isEmpty() && !_input->isHidden()) {
		p.setBrush(st::historyComposeAreaBg);

		auto border = st::windowFg->c;
		border.setAlphaF(0.3);
		const auto pw = 1.5;
		const auto half = pw / 2.0;
		p.setPen(QPen(border, pw));
		p.setRenderHint(QPainter::Antialiasing);
		p.drawRoundedRect(QRectF(_inputBoxRect).adjusted(half, half, -half, -half), st::mimicryInputBarRadius, st::mimicryInputBarRadius);
	}

}

void Sidebar::updateLayout() {
	const auto w = width();
	const auto h = height();
	if (w <= 0 || h <= 0) return;

	_input->show();
	_sendButton->show();
	_modelLabel->show();
	if (_modelArrow) _modelArrow->show();
	if (_menuButton) _menuButton->show();
	_scroll->show();

	if (_headerOverlay) _headerOverlay->setGeometry(0, 0, w, st::topBarHeight);
	{
		const auto menuBtnW = _menuButton ? (_menuButton->width() + 12) : 0;
		const auto maxNameW = w * 4 / 5 - kPadding - menuBtnW;
		_chatNameLabel->resizeToNaturalWidth(qMax(1, maxNameW));
	}
	_chatNameLabel->moveToLeft(kPadding + 2, (st::topBarHeight - _chatNameLabel->height()) / 2);
	if (_menuButton) {
		_menuButton->moveToRight(4, (st::topBarHeight - _menuButton->height()) / 2, w);
	}
	if (_badgeOverlay && _menuButton) {
		const auto mx = _menuButton->x() + _menuButton->width() - st::mimicryBadgeSize + 2;
		const auto my = _menuButton->y() - 2;
		_badgeOverlay->moveToLeft(mx, my);
		_badgeOverlay->raise();
	}

	const auto pad = st::mimicryInputBarPadding;
	const auto innerPad = 6;
	const auto inputWidth = w - pad * 2 - innerPad * 2;
	// Only set the WIDTH; the InputField owns its own (content-driven, min/max
	// clamped) height. Forcing the height to mimicryInputMaxHeight here made
	// the field snap back to its content height and emit heightChanges() —
	// which is wired to call_delayed(0) → updateLayout → back to here, an
	// every-event-loop-tick feedback loop that pegged the UI thread at 100%
	// (the whole-app fps drop after a few resizes). Resizing to the field's
	// current height is a no-op once stable, so the loop can't sustain.
	_input->resize(inputWidth, _input->height());
	const auto inputHeight = _input->height();
	const auto inputBarHeight = inputHeight + kBottomRowHeight + pad * 2;
	const auto barTop = h - pad - inputBarHeight;

	_inputBoxRect = QRect(pad, barTop, w - pad * 2, inputBarHeight);
	_input->move(pad + innerPad, barTop + innerPad);

	const auto bottomRowY = _inputBoxRect.bottom() - pad - _sendButton->height() + 2;
	const auto textLeft = _inputBoxRect.x() + innerPad + st::mimicryInput.textMargins.left();
	
	_modelLabel->moveToLeft(textLeft, bottomRowY + (_sendButton->height() - _modelLabel->height()) / 2);
	if (_modelArrow) {
		_modelArrow->moveToLeft(textLeft + _modelLabel->width() + 2, bottomRowY + (_sendButton->height() - _modelArrow->height()) / 2);
	}

	const auto afterModelX = _modelArrow
		? (_modelArrow->x() + _modelArrow->width())
		: (textLeft + _modelLabel->width() + 2);
	if (_queueCountLabel && !_queueCountLabel->isHidden()) {
		_queueCountLabel->moveToLeft(afterModelX + 8, bottomRowY + (_sendButton->height() - _queueCountLabel->height()) / 2);
	}

	_sendButton->moveToRight(pad + pad, bottomRowY);

	auto meterRight = pad * 2 + _sendButton->width() + 8;
	if (_contextRing) {
		_contextRing->moveToRight(
			meterRight,
			bottomRowY + (_sendButton->height() - _contextRing->height()) / 2);
		meterRight += _contextRing->width() + 6;
	}
	if (_contextMeterLabel && !_contextMeterLabel->isHidden()) {
		_contextMeterLabel->moveToRight(
			meterRight,
			bottomRowY + (_sendButton->height() - _contextMeterLabel->height()) / 2);
	}

	// The error banner floats above the input row. It is NOT part of the
	// chat log layout — it does not shrink the scroll area, and closing
	// it does not have to re-expand anything.
	if (_errorBanner && !_errorBanner->isHidden()) {
		const auto bannerHeight = _errorBanner->contentHeight(_inputBoxRect.width());
		_errorBanner->setGeometry(
			_inputBoxRect.x(),
			_inputBoxRect.y() - 10 - bannerHeight,
			_inputBoxRect.width(),
			bannerHeight);
		_errorBanner->raise();
	}

	const auto scrollTop = st::topBarHeight;
	const auto scrollH = _inputBoxRect.y() - scrollTop - pad;
	_scroll->setGeometry(0, scrollTop, w, qMax(0, scrollH));
	_logInner->resize(w, qMax(_logInner->height(), scrollH));
	resizeAllLogContent();
	if (_resizePending) {
		resizeVisiblePoolSlots();
	}
	updateCardPositions();

	if (_stickyPromptBox) {
		_stickyPromptBox->hide();
	}
	if (_panelVisible) {
		updatePanelGeometry();
	}
}

void Sidebar::toggleStopMode(bool isStopping) {
	_stopMode = isStopping;
	if (isStopping) {
		_sendButton->setIconOverride(
			&st::mimicryStopIcon.icon,
			&st::mimicryStopIcon.iconOver);
	} else {
		_sendButton->setIconOverride(nullptr, nullptr);
	}
	for (auto &slot : _cardPool) {
		updateCardStopButton(slot);
	}
}

void Sidebar::updateCardStopButton(CardSlot &slot) {
	if (!slot.cardStopBtn || !slot.card) {
		return;
	}
	const auto show = _stopMode
		&& slot.boundIndex >= 0
		&& slot.boundIndex == lastUserEntryIndex()
		&& slot.boundIndex != _editingCardSlotIndex;
	if (!show) {
		slot.cardStopBtn->hide();
		return;
	}
	const auto sz = slot.cardStopBtn->height();
	slot.cardStopBtn->moveToRight(
		kMsgPadding,
		(slot.card->height() - sz) / 2,
		slot.card->width());
	slot.cardStopBtn->show();
	slot.cardStopBtn->raise();
	if (slot.startOverBtn) {
		slot.startOverBtn->hide();
	}
}

bool Sidebar::eventFilter(QObject *obj, QEvent *event) {
	// The in-window overlays (model menus, context-usage panel) follow
	// alt-tab and virtual desktops for free; they just need to fold when
	// the window deactivates or changes size under them.
	if ((_menuBackdrop || _usagePanel)
		&& obj == window()
		&& (event->type() == QEvent::WindowDeactivate
			|| event->type() == QEvent::Resize)) {
		closeModelMenus();
		closeUsagePanel();
	}
	if ((_menuBackdrop || _usagePanel)
		&& event->type() == QEvent::KeyPress
		&& static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
		closeModelMenus();
		closeUsagePanel();
		return true;
	}

	// Hover tracking for per-turn frames. Every mouse move that
	// reaches our filter — whether it landed on the inline editor,
	// a label inside the log, the scroll viewport, or the bare
	// `_logInner` — feeds the hover-state machine. We piggyback on
	// the qApp filter installed for the inline editor and / or the
	// cross-label selection drag; when neither owner has it
	// installed the labels (which always have us as a filter)
	// still funnel their MouseMove through here.
	if (event->type() == QEvent::MouseMove && !_aiTurns.empty()) {
		const auto *me = static_cast<QMouseEvent*>(event);
		updateTurnHover(me->globalPos());
	}

	// Window deactivate / application deactivate: wipe the cross-
	// label selection. FlatLabel clears `_selection` from its own
	// `focusOutEvent`, but only on the single label that holds
	// keyboard focus — every other label keeps its highlight, which
	// is the "some lose, some stay" mess on alt-tab. Wiping the
	// whole snapshot here makes the result consistent: alt-tab away
	// → no highlight; come back → drag again from scratch.
	if ((event->type() == QEvent::WindowDeactivate
			|| event->type() == QEvent::ApplicationDeactivate)
		&& hasCrossLabelSelection()) {
		clearCrossLabelSelection();
	}

	// Inline editor click-outside dismissal. We install ourselves as
	// an application-wide event filter (`qApp->installEventFilter`)
	// when the editor opens, and uninstall on close. Any mouse press
	// not landing on the editor panel (or its shadow) discards the
	// edits and shuts the panel. Clicks on toolbars / menus inside
	// the editor itself stay live because they re-enter through the
	// panel's own children. We do this here instead of with a
	// dedicated overlay because the user MUST still be able to scroll
	// the chat / interact with everything else; an overlay would
	// swallow those interactions.
	if (_inlineEditorPanel
		&& _inlineEditorClickOutsideFilterInstalled
		&& !_inlineEditorModalShowing
		&& event->type() == QEvent::MouseButtonPress) {
		const auto *me = static_cast<QMouseEvent*>(event);
		if (!inlineEditorContainsGlobalPos(me->globalPos())) {
			closeInlineEditor();
			// Do NOT consume — let the original target receive the
			// click, so the user's focus naturally lands wherever
			// they clicked (e.g. the main input field).
		}
	}

	// Ctrl+C while a cross-label selection is active: route the copy
	// no matter who currently has keyboard focus. The qApp-level
	// filter we installed at activation time puts every key event
	// through here first, so returning `true` swallows the event
	// before the input field / any other focused widget can react.
	if (_selAppFilterInstalled
		&& _selActive
		&& event->type() == QEvent::KeyPress) {
		const auto *ke = static_cast<QKeyEvent*>(event);
		if (ke->matches(QKeySequence::Copy)) {
			copyCrossLabelSelectionToClipboard();
			return true;
		}
		if (ke->key() == Qt::Key_Escape) {
			clearCrossLabelSelection();
			return true;
		}
	}

	// (Per-bubble hover border + per-slot 3-dot menu were removed
	// in favour of the per-turn frame's footer. We keep the
	// `_isHoveredFlag` field for compatibility with paths that
	// still read it but never flip it true here.)

	// Hover-only "start over" arrow on user cards. Each card forwards
	// its Enter/Leave events through this filter so we only paint the
	// arrow on the currently-hovered card. We track by walking the
	// pool because the bound entry index may shift between paints.
	if ((event->type() == QEvent::Enter
			|| event->type() == QEvent::Leave)
		&& obj
		&& obj->inherits("Ui::AbstractButton")) {
		for (auto &slot : _cardPool) {
			if (slot.card == obj && slot.boundIndex >= 0) {
				if (slot.startOverBtn) {
					// Don't paint the arrow on a card that currently
					// has the inline editor open — the editor sits
					// over the card and the arrow would peek out
					// from under it. Same logic for the last card
					// while a stream is in flight: that card already
					// shows the cardStopBtn (in toggleStopMode);
					// stacking a second affordance on the same edge
					// is just noise. We re-show the arrow when the
					// hover settles on a non-editing, non-loading
					// card.
					const bool isEditing
						= (slot.boundIndex == _editingCardSlotIndex);
					const bool last = (slot.boundIndex
						== lastUserEntryIndex());
					const bool blockedByStop = (last && _loading);
					if (event->type() == QEvent::Enter
						&& !isEditing && !blockedByStop) {
						slot.startOverBtn->show();
						slot.startOverBtn->raise();
					} else {
						slot.startOverBtn->hide();
					}
				}
				break;
			}
		}
	}

	// Cross-FlatLabel character-level drag-select state machine.
	// Press on a selectable FlatLabel arms the controller; once the
	// cursor moves past `QApplication::startDragDistance()` the
	// drag goes "active" and from then on every move drives each
	// label's own `TextSelection` programmatically — anchor label
	// gets {anchor.char, length} or {0, anchor.char} depending on
	// drag direction, every middle label gets {0, length}, and the
	// label under the cursor gets {0, current.char} or
	// {current.char, length}. Native FlatLabel highlight rendering
	// does the rest; no overlay widget is involved.
	{
		const auto t = event->type();
		if ((t == QEvent::MouseButtonPress
			|| t == QEvent::MouseMove
			|| t == QEvent::MouseButtonRelease)
			&& obj
			&& obj->isWidgetType()) {
			const auto *me = static_cast<QMouseEvent*>(event);
			const auto globalPos = me->globalPos();
			const bool inLogScope = _logInner
				&& _logInner->rect().contains(
					_logInner->mapFromGlobal(globalPos));

			if (t == QEvent::MouseButtonPress) {
				// ANY mouse press wipes the previous cross-label
				// selection — left, right, middle, doesn't matter.
				// User spec: "pressed anything = remove copy
				// layout". The right-click menu, the middle-button
				// fallback, the panel toolbar — every press point
				// should drop a stale highlight, otherwise the
				// selection feels sticky and users can't tell
				// whether a press did anything.
				if (hasCrossLabelSelection()) {
					clearCrossLabelSelection();
				}
				_selPressAnchor = LabelRef();
				_selCurrent = LabelRef();
				_selArmed = false;
				_selActive = false;
			}
			if (t == QEvent::MouseButtonPress
				&& me->button() == Qt::LeftButton) {
				// Re-arm only on left-press inside the log on a
				// FlatLabel — drag-select is left-button only.
				if (inLogScope) {
					auto *here = labelAt(globalPos);
					if (here && here->selectable()) {
						_selPressGlobal = globalPos;
						_selPressAnchor.label = here;
						_selPressAnchor.charIdx = int(
							here->symbolAt(here->mapFromGlobal(globalPos)));
						_selCurrent = _selPressAnchor;
						_selArmed = true;
					}
				}
				// Don't return true — let FlatLabel handle the
				// press for native intra-label selection if it
				// turns out to be a single-label drag.
			} else if (t == QEvent::MouseMove
				&& _selArmed
				&& _selPressAnchor.label) {
				if (!(me->buttons() & Qt::LeftButton)) {
					_selArmed = false;
				} else {
					const auto delta = globalPos - _selPressGlobal;
					if (!_selActive
						&& delta.manhattanLength()
							> QApplication::startDragDistance()) {
						_selActive = true;
						_selVisibleLabels.clear();
						const auto labels
							= collectVisibleSelectableLabels();
						_selVisibleLabels.reserve(labels.size());
						for (auto *l : labels) {
							_selVisibleLabels.append(
								QPointer<Ui::FlatLabel>(l));
						}
						// Tear down FlatLabel's internal drag-action
						// state on every snapshot label. The press
						// already armed `_dragAction = Selecting` on
						// the anchor; without this, every passive
						// move would have FlatLabel rewrite the
						// anchor's `_selection` to follow the
						// cursor (mouse-tracking is on for selectable
						// labels) — which looked exactly like "the
						// drag goes on after release".
						for (const auto &lp : _selVisibleLabels) {
							if (lp) lp->cancelInternalDragAction();
						}
						if (!_selAppFilterInstalled) {
							// qApp filter is already permanently installed
							// for hover tracking; just flag intent so the
							// Ctrl+C interception branch wakes up.
							_selAppFilterInstalled = true;
						}
					}
					if (_selActive) {
						// Re-snapshot visible labels every move so
						// scrolling mid-drag (or new bubbles
						// appearing during streaming) doesn't leave
						// the selection stuck on a stale set. Clear
						// any old selections first so labels that
						// scrolled out of view don't keep painting
						// a stale highlight.
						{
							for (const auto &lp : _selVisibleLabels) {
								if (lp) {
									lp->setSelection(TextSelection{ 0, 0 });
								}
							}
							_selVisibleLabels.clear();
							const auto labels
								= collectVisibleSelectableLabels();
							_selVisibleLabels.reserve(labels.size());
							for (auto *l : labels) {
								_selVisibleLabels.append(
									QPointer<Ui::FlatLabel>(l));
							}
							// Same cancel as above; protects newly
							// scrolled-in labels that may have stale
							// FlatLabel state from previous drags.
							for (const auto &lp : _selVisibleLabels) {
								if (lp) lp->cancelInternalDragAction();
							}
						}
						auto *here = labelAt(globalPos);
						// Card labels are parented to the Sidebar
						// (not `_logInner`) — `mapTo` would assert.
						// Use a global round-trip for the y-only
						// comparison so it works across hierarchies.
						const auto anchorY = _selPressAnchor.label
							? _logInner->mapFromGlobal(
								_selPressAnchor.label->mapToGlobal(
									QPoint(0, 0))).y()
							: 0;
						if (here) {
							_selCurrent.label = here;
							if (here->selectable()) {
								_selCurrent.charIdx = int(
									here->symbolAt(
										here->mapFromGlobal(globalPos)));
							} else {
								// Non-selectable header (e.g.,
								// "Explored for X.Xs"): we still want
								// the entire row included in the
								// highlight, so pick the charIdx that
								// causes `updateCrossLabelSelection`
								// to emit `{0, len}` on this row.
								const auto hereY = _logInner->mapFromGlobal(
									here->mapToGlobal(QPoint(0, 0))).y();
								const bool down = (anchorY < hereY);
								_selCurrent.charIdx = down
									? int(here->textLength())
									: 0;
							}
						} else {
							// Cursor in true gutter (between rows,
							// outside log): clamp to nearest label,
							// char 0 if above, char-end if below.
							Ui::FlatLabel *closest = nullptr;
							int bestDy = INT_MAX;
							bool above = false;
							for (const auto &lp : _selVisibleLabels) {
								if (!lp || !lp->isVisible()) continue;
								const auto tl = lp->mapToGlobal(QPoint(0, 0));
								const QRect r(tl, lp->size());
								const int cy = globalPos.y();
								int dy;
								bool thisAbove = false;
								if (cy < r.top()) {
									dy = r.top() - cy;
									thisAbove = true;
								} else if (cy > r.bottom()) {
									dy = cy - r.bottom();
								} else {
									closest = lp.data();
									above = false;
									bestDy = 0;
									break;
								}
								if (dy < bestDy) {
									bestDy = dy;
									closest = lp.data();
									above = thisAbove;
								}
							}
							if (closest) {
								_selCurrent.label = closest;
								_selCurrent.charIdx = above
									? 0
									: int(closest->textLength());
							}
						}
						updateCrossLabelSelection();
						return true;
					}
				}
			} else if (t == QEvent::MouseButtonRelease
				&& me->button() == Qt::LeftButton) {
				if (_selArmed && _selActive) {
					_selArmed = false;
					// Tear down FlatLabel's internal drag-action on
					// every label we touched. The press armed
					// `_dragAction = Selecting` on the anchor; if we
					// don't reset it now, every passive move after
					// release would have FlatLabel rewrite the
					// anchor's `_selection` to follow the cursor —
					// the "still dragging without LMB" bug.
					for (const auto &lp : _selVisibleLabels) {
						if (lp) lp->cancelInternalDragAction();
					}
					return true;
				}
				_selArmed = false;
			}
		}
	}

	// Step 7: click-vs-drag tracking on user cards. The card itself
	// (an AbstractButton) emits `clicks()` whether the user quickly
	// clicked (→ open editor) or pressed-and-dragged across siblings
	// (→ start a sidebar drag-select). The label inside the card
	// (FlatLabel) traps any press that lands on the text glyphs and
	// would never let it reach the AbstractButton on its own — that
	// was the "clicks on text don't open editor" bug. So we run the
	// same press / move / release tracking on BOTH the card and its
	// inner label, and on a clean label release we open the editor
	// by hand because the card's `clicks()` signal won't fire for
	// label-targeted clicks.
	{
		const auto t = event->type();
		if (obj
			&& (t == QEvent::MouseButtonPress
				|| t == QEvent::MouseMove
				|| t == QEvent::MouseButtonRelease)) {
			CardSlot *cardSlot = nullptr;
			bool isLabelTarget = false;
			for (auto &slot : _cardPool) {
				if (slot.card == obj) {
					cardSlot = &slot;
					break;
				}
				if (slot.label == obj) {
					cardSlot = &slot;
					isLabelTarget = true;
					break;
				}
			}
			if (cardSlot) {
				auto &slot = *cardSlot;
				const auto *me = static_cast<QMouseEvent*>(event);
				// Defensive reset: when the cross-label selection
				// drag consumed the original release, this card
				// filter never saw the matching MouseButtonRelease,
				// so `_pressArmed` stayed `true` indefinitely. A
				// later move without LMB held would then look like
				// "the user is still holding the button" and the
				// IBeam cursor / drag-detection paths would fire
				// on stray motion. Clear it the moment the button
				// is no longer down.
				if (t == QEvent::MouseMove
					&& !(me->buttons() & Qt::LeftButton)
					&& slot._pressArmed) {
					slot._pressArmed = false;
					slot._pressWasDrag = false;
				}
				if (t == QEvent::MouseButtonPress) {
					if (me->button() == Qt::LeftButton) {
						slot._pressGlobal = me->globalPos();
						slot._pressArmed = true;
						slot._pressWasDrag = false;
					}
					if (isLabelTarget) {
						// Don't let the FlatLabel "see" the press —
						// without consuming, FlatLabel's internal
						// drag/selection state machine fights us
						// over the same event sequence.
						return true;
					}
				} else if (t == QEvent::MouseMove
					&& slot._pressArmed
					&& !slot._pressWasDrag) {
					const auto delta = me->globalPos() - slot._pressGlobal;
					if (delta.manhattanLength()
						> QApplication::startDragDistance()) {
						slot._pressWasDrag = true;
					}
					if (isLabelTarget) return true;
				} else if (t == QEvent::MouseMove && isLabelTarget) {
					// Always swallow label moves so FlatLabel can't
					// flicker an IBeam cursor under us.
					return true;
				} else if (t == QEvent::MouseButtonRelease) {
					const bool wasDrag = slot._pressWasDrag;
					const bool wasArmed = slot._pressArmed
						&& me->button() == Qt::LeftButton;
					slot._pressArmed = false;
					if (isLabelTarget) {
						// Label swallowed the press; the card's
						// `clicks()` signal can't fire. We replicate
						// the card's open-editor behaviour here.
						slot._pressWasDrag = false;
						if (wasArmed && !wasDrag && slot.boundIndex >= 0) {
							const int idx = slot.boundIndex;
							base::call_delayed(0, this, [this, idx] {
								openInlineEditor(idx);
							});
						}
						return true;
					}
					// For card-targeted releases we leave
					// `_pressWasDrag` alone so the card's
					// `clicks()` handler can read it (the click
					// signal fires after release).
				}
			}
		}
	}

	// Panel search field must handle all its own events;
	// don't let the sidebar filter interfere or propagate
	// key/focus events up to Telegram's global search.
	if (_panelSearchField
		&& (obj == _panelSearchField
			|| _panelSearchField->isAncestorOf(
				qobject_cast<QWidget*>(obj)))) {
		if (event->type() == QEvent::KeyPress) {
			const auto ke = static_cast<QKeyEvent*>(event);
			if (ke->key() == Qt::Key_Tab || ke->key() == Qt::Key_Backtab) {
				return true;
			}
		}
		return false;
	}

	if (obj == _modelLabel.data() && event->type() == QEvent::MouseButtonPress) {
		showModelMenu();
		return true;
	}
	const auto objName = qobject_cast<QWidget*>(obj)
		? static_cast<QWidget*>(obj)->objectName()
		: QString();
	if ((objName == u"mimicryModeLabel"_q || objName == u"mimicryModeArrow"_q)
		&& event->type() == QEvent::MouseButtonPress) {
		auto menu = base::make_unique_q<Ui::PopupMenu>(this);
		menu->addAction(
			(actionAutoMode() ? u"\u2713 "_q : u"    "_q) + u"Auto"_q,
			[this] {
				Core::App().settings().setMimicryAutoMode(true);
				Core::App().saveSettingsDelayed();
				for (auto *w : findChildrenByClass(_logInner, "Ui::FlatLabel", u"mimicryModeLabel"_q)) {
					static_cast<Ui::FlatLabel*>(w)->setText(u"Auto"_q);
				}
				updatePool();
				if (findActionPendingIndex() >= 0 && _streamRequestId.isEmpty()) {
					_loading = true;
					toggleStopMode(true);
					appendThinkingBubble();
					sendChatRequestStream(u"ACTION_AUTO_VERIFY"_q,
						[=](const QString &) {},
						[=](const QString &) {},
						[=] {});
				}
			});
		menu->addAction(
			(!actionAutoMode() ? u"\u2713 "_q : u"    "_q) + u"Manual"_q,
			[this] {
				Core::App().settings().setMimicryAutoMode(false);
				Core::App().saveSettingsDelayed();
				for (auto *w : findChildrenByClass(_logInner, "Ui::FlatLabel", u"mimicryModeLabel"_q)) {
					static_cast<Ui::FlatLabel*>(w)->setText(u"Manual"_q);
				}
				updatePool();
			});
		menu->popup(QCursor::pos());
		menu.release();
		return true;
	}

	// Per user spec: toggle bubbles ONLY when the click lands on the
	// header strip itself ("Exploring/Explored for X.Xs", "Thinking/
	// Thought for X.Xs"). Clicks on the body — inner thought rows,
	// grep rows, expanded thought content — must never propagate up
	// into a wrapper-collapse or thought-collapse. Each bubble has its
	// own dedicated header label and chevron icon — those are the only
	// widgets we install our filter on, and the only places that fire
	// the toggle. The bubble itself stays passive (no cursor change,
	// no toggle); body labels handle their own selection and don't
	// reach this filter at all (FlatLabel's mousePress runs after our
	// filter returns false from the body). This was a deliberate move
	// away from the earlier "is the click in the header strip Y-range"
	// heuristic, which forced the bubble to swallow body clicks just
	// to keep them from triggering the toggle and made body text
	// look clickable (cursor-strip complaint).
	const auto isHeaderTarget = [&](
			Ui::FlatLabel *header,
			Ui::IconButton *chevron) {
		if (event->type() != QEvent::MouseButtonPress) return false;
		const auto *me = static_cast<QMouseEvent*>(event);
		if (me->button() != Qt::LeftButton) return false;
		return (header && obj == header)
			|| (chevron && obj == chevron);
	};

	// Exploration wrapper expand/collapse — first the live wrapper.
	if (_explorationBubble
		&& isHeaderTarget(_explorationHeader, _explorationChevron)) {
		toggleExplorationExpanded();
		return true;
	}
	// Then any of the previously finalised wrappers. We can't reuse
	// the live `_exploration*` pointers for these — `endExploration`
	// nulls them so the next `exploration_start` builds a fresh
	// wrapper, which is why a finished "Explored for X.Xs" used to
	// stop responding to clicks. Storing the closed wrappers in a
	// vector keeps them individually toggleable for the rest of the
	// session.
	for (auto &fx : _finishedExplorations) {
		if (fx.bubble && isHeaderTarget(fx.header, fx.chevron)) {
			toggleFinishedExploration(fx);
			return true;
		}
	}

	// Finished inner thoughts (live wrapper, after finalize) — these
	// share a parent (`_explorationInner` or finished `fx.inner`) with
	// any still-streaming thought, so we check them first. They're
	// initially collapsed (the wrapper shows compact "Thought for
	// X.Xs ▸" rows), and clicking re-expands them.
	for (auto &ft : _finishedInnerThoughts) {
		if (ft.bubble && isHeaderTarget(ft.header, ft.chevron)) {
			toggleFinishedInnerThought(ft);
			return true;
		}
	}

	// Streaming thought bubble expand/collapse (lives during streaming
	// AND, inside an exploration, after finalize until exploration_end).
	if (_streamingThoughtBubble
		&& isHeaderTarget(_streamingThoughtHeader, _streamingThoughtChevron)) {
		toggleStreamingThoughtCollapsed();
		return true;
	}

	// Thought expand/collapse via pool slots — toggle when the user
	// clicks the slot's summary header or chevron.
	if (event->type() == QEvent::MouseButtonPress) {
		for (auto &s : _aiPool) {
			if (s.boundIndex < 0
				|| s.boundIndex >= _logEntries.size()
				|| _logEntries[s.boundIndex].role != u"thought"_q) {
				continue;
			}
			const bool hit = (s.summary && obj == s.summary)
				|| (s.chevron && obj == s.chevron);
			if (!hit) continue;
			const auto *me = static_cast<QMouseEvent*>(event);
			if (me->button() != Qt::LeftButton) continue;
			{
				auto &entry = _logEntries[s.boundIndex];

				// Scroll anchoring
				const auto anchorIdx = findFirstVisible(_scroll->scrollTop());
				const auto anchorOffset = (anchorIdx < _cumulativeY.size())
					? (_scroll->scrollTop() - _cumulativeY[anchorIdx])
					: 0;

				entry.expanded = !entry.expanded;
				const auto w = availableTextWidth();
				entry.cachedHeight = measureEntryHeight(entry.role, entry.text, w, entry.expanded);

				rebuildCumulativeY();

				// Restore scroll anchor
				if (anchorIdx < _cumulativeY.size()) {
					_scroll->scrollToY(_cumulativeY[anchorIdx] + anchorOffset);
				}

				updatePool();
				_logHeight = _totalLogHeight;

				const auto indicatorY = _logHeight + kMsgSpacing;
				if (_routingBubble && _routingBubble->isVisible()) {
					_routingBubble->moveToLeft(contentLeftOffset(), indicatorY);
					_logHeight = _routingBubble->y() + _routingBubble->height();
				}
				if (_draftingBubble && _draftingBubble->isVisible()) {
					_draftingBubble->moveToLeft(contentLeftOffset(), indicatorY);
					_logHeight = _draftingBubble->y() + _draftingBubble->height();
				}
				if (_streamingThoughtBubble && _streamingThoughtBubble->isVisible()) {
					_streamingThoughtBubble->moveToLeft(contentLeftOffset(), indicatorY);
					_logHeight = _streamingThoughtBubble->y() + _streamingThoughtBubble->height();
				}
				if (_streamingResponseBubble && _streamingResponseBubble->isVisible()) {
					_streamingResponseBubble->moveToLeft(contentLeftOffset(), indicatorY);
					_logHeight = _streamingResponseBubble->y() + _streamingResponseBubble->height();
				}
				recountSpacer();

				return true;
			}
		}
	}

	if (obj == window() && event->type() == QEvent::Resize) {
		if (_panelVisible) {
			updatePanelGeometry();
		}
		if (!_bgRedrawScheduled) {
			_bgRedrawScheduled = true;
			base::call_delayed(200, this, [=] {
				_bgRedrawScheduled = false;
				performBackgroundRedraw();
			});
		}
	}
	if (obj == parentWidget() && event->type() == QEvent::Resize) {
		if (_panelVisible) {
			updatePanelGeometry();
		}
	}

	if (event->type() == QEvent::Wheel) {
		if (obj == _headerOverlay.data()) {
			QCoreApplication::sendEvent(_scroll->viewport(), event);
			return true;
		}
	}

	const auto isScrollWidget = _scroll && (
		obj == _scroll.data()
		|| obj == _scroll->viewport()
		|| obj == _logInner
		|| _scroll->isAncestorOf(qobject_cast<QWidget*>(obj)));

	if (isScrollWidget && event->type() == QEvent::MouseButtonPress) {
		auto *me = static_cast<QMouseEvent*>(event);
		if (me->button() == Qt::LeftButton) {
			const auto gp = me->globalPos();
			_pressedCardIndex = -1;
			for (int i = int(_userCards.size()) - 1; i >= 0; --i) {
				if (!_userCards[i].card || !_userCards[i].card->isVisible()) continue;
				if (hasChildOfType(_userCards[i].card, "Ui::InputField")) continue;
				const auto cl = _userCards[i].card->mapFromGlobal(gp);
				if (_userCards[i].card->rect().contains(cl)) {
					_pressedCardIndex = i;
					return true;
				}
			}
		}
	}

	if (isScrollWidget && event->type() == QEvent::MouseButtonRelease && _pressedCardIndex >= 0) {
		const auto idx = _pressedCardIndex;
		_pressedCardIndex = -1;
		auto *me = static_cast<QMouseEvent*>(event);
		if (me->button() == Qt::LeftButton && idx < int(_userCards.size())) {
			const auto &uc = _userCards[idx];
			if (uc.card && uc.card->isVisible()
				&& !hasChildOfType(uc.card, "Ui::InputField")) {
				const auto gp = me->globalPos();
				const auto cl = uc.card->mapFromGlobal(gp);
				if (uc.card->rect().contains(cl)) {
					auto *stopBtn = static_cast<Ui::IconButton*>(findChildByClass(uc.card, "Ui::IconButton", u"cardStopBtn"_q));
					if (stopBtn && stopBtn->isVisible()) {
						const auto sl = stopBtn->mapFromGlobal(gp);
						if (stopBtn->rect().contains(sl)) {
							if (findActionPendingIndex() >= 0) {
								base::call_delayed(0, this, [this] { declinePendingAction(); });
							} else if (!_streamRequestId.isEmpty()) {
								Mimicry::Rpc::CancelStreaming(_streamRequestId);
							}
							return true;
						}
					}
					if (uc.onClick) uc.onClick();
				}
			}
		}
		return true;
	}

	return RpWidget::eventFilter(obj, event);
}

namespace {

[[nodiscard]] QString ModelPrefsPath() {
	return Mimicry::Context::RagDir() + u"/model_prefs.json"_q;
}

[[nodiscard]] QJsonObject LoadModelPrefs() {
	QFile f(ModelPrefsPath());
	if (!f.open(QIODevice::ReadOnly)) {
		return QJsonObject();
	}
	return QJsonDocument::fromJson(f.readAll()).object();
}

void StoreModelPrefs(const QJsonObject &all) {
	QFile f(ModelPrefsPath());
	if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		f.write(QJsonDocument(all).toJson(QJsonDocument::Compact));
	}
}

[[nodiscard]] QString FormatTokens(qint64 n) {
	if (n >= 1000000) {
		return ((n % 1000000) == 0)
			? QString::number(n / 1000000) + u"M"_q
			: QString::number(double(n) / 1000000.0, 'f', 1) + u"M"_q;
	} else if (n >= 1000) {
		return ((n % 1000) == 0)
			? QString::number(n / 1000) + u"K"_q
			: QString::number(double(n) / 1000.0, 'f', 1) + u"K"_q;
	}
	return QString::number(n);
}

// Category palette for the Context Usage bar + legend (fixed hues so the
// same category keeps its color between updates; order matches the
// server-sent breakdown order).
static const QColor kCategoryColors[] = {
	QColor(0x8a, 0x8f, 0x98), // gray
	QColor(0xa7, 0x8b, 0xfa), // purple
	QColor(0x34, 0xd3, 0x99), // green
	QColor(0xf5, 0x9e, 0x0b), // amber
	QColor(0x60, 0xa5, 0xfa), // blue
	QColor(0xf4, 0x72, 0xb6), // pink
	QColor(0x2d, 0xd4, 0xbf), // teal
	QColor(0x94, 0xa3, 0xb8), // slate
};
constexpr auto kCategoryColorCount = int(sizeof(kCategoryColors) / sizeof(kCategoryColors[0]));

// Rough weight of the planner system prompt + perception + scaffolding —
// the client-side bridge shown before the server reports the provider's
// real count for this chat.
constexpr auto kBaselineContextTokens = qint64(5000);

// A real stroked checkmark — font glyphs render too thin at menu sizes.
constexpr auto kBoldCheckSize = 13;

void PaintBoldCheck(QPainter &p, int left, int top, const style::color &color) {
	auto pen = QPen(color->c);
	pen.setWidthF(2.4);
	pen.setCapStyle(Qt::RoundCap);
	pen.setJoinStyle(Qt::RoundJoin);
	const auto hadAA = p.testRenderHint(QPainter::Antialiasing);
	p.setRenderHint(QPainter::Antialiasing, true);
	auto path = QPainterPath();
	path.moveTo(left + 1.6, top + 7.4);
	path.lineTo(left + 5.0, top + 10.6);
	path.lineTo(left + 11.4, top + 2.4);
	p.strokePath(path, pen);
	if (!hadAA) {
		p.setRenderHint(QPainter::Antialiasing, false);
	}
}

// One overlay panel: a rounded in-window container wrapping a Menu. The
// container resizes with the menu and paints the outer layer (bg, hairline
// border) the OS popup shell used to provide.
[[nodiscard]] std::pair<Ui::RpWidget*, Ui::Menu::Menu*> CreateMenuPanel(
		not_null<QWidget*> host) {
	constexpr auto kPadV = 6;
	const auto panel = Ui::CreateChild<Ui::RpWidget>(host.get());
	const auto menu = Ui::CreateChild<Ui::Menu::Menu>(
		panel,
		st::mimicryPopupMenu.menu);
	menu->setTriggeredCallback([](const Ui::Menu::CallbackData &data) {
		if (data.action) {
			data.action->trigger();
		}
	});
	menu->move(1, kPadV);
	menu->sizeValue() | rpl::on_next([=](QSize size) {
		panel->resize(size.width() + 2, size.height() + kPadV * 2);
	}, panel->lifetime());
	panel->paintRequest() | rpl::on_next([=](QRect) {
		auto p = QPainter(panel);
		p.setRenderHint(QPainter::Antialiasing, true);
		auto pen = QPen(st::shadowFg->c);
		pen.setWidthF(1.);
		p.setPen(pen);
		p.setBrush(st::windowBg);
		p.drawRoundedRect(
			QRectF(panel->rect()).adjusted(0.5, 0.5, -0.5, -0.5),
			10.,
			10.);
	}, panel->lifetime());
	panel->show();
	return { panel, menu };
}

// One row of the model picker, Cursor-style: name flush left with the
// model's current effort dimmed beside it, checkmark flush right on the
// current row, and a quiet "Edit" affordance beside the checkmark that
// opens the per-model knobs panel NEXT TO this menu. Which zone was hit
// is recorded on release and read back by the action callback after the
// menu triggers it.
class ModelRowItem final : public Ui::Menu::ItemBase {
public:
	ModelRowItem(
		not_null<Ui::Menu::Menu*> parent,
		const style::Menu &st,
		const QString &name,
		Fn<QString()> effort,
		Fn<bool()> current)
	: Ui::Menu::ItemBase(parent, st)
	, _st(st)
	, _name(name)
	, _effort(std::move(effort))
	, _current(std::move(current))
	, _action(Ui::CreateChild<QAction>(parent.get())) {
		enableMouseSelecting();
		setMouseTracking(true);
		setPreventClose(true);
		// Selection moves between rows while the menu is open, so every
		// row reserves the full Edit + checkmark width up front.
		const auto rightWidth
			= st::mimicryMenuEditFont->width(u"Edit"_q) + 12 + kBoldCheckSize;
		const auto effortNow = _effort ? _effort() : QString();
		const auto effortWidth = effortNow.isEmpty()
			? 0
			: (st::mimicryMenuSubFont->width(mindMark() + effortNow) + 8);
		setMinWidth(std::min(
			_st.itemPadding.left()
				+ _st.itemStyle.font->width(_name)
				+ effortWidth
				+ 24
				+ rightWidth
				+ _st.itemPadding.right(),
			int(_st.widthMax)));
		parent->widthValue() | rpl::on_next([=](int width) {
			resize(width, contentHeight());
		}, lifetime());
	}

	[[nodiscard]] bool editClicked() const {
		return _editClicked;
	}

	not_null<QAction*> action() const override {
		return _action;
	}
	bool isEnabled() const override {
		return true;
	}

protected:
	int contentHeight() const override {
		return _st.itemPadding.top()
			+ _st.itemStyle.font->height
			+ _st.itemPadding.bottom();
	}

	void paintEvent(QPaintEvent*) override {
		auto p = QPainter(this);
		const auto selected = isSelected();
		p.fillRect(rect(), selected ? _st.itemBgOver : _st.itemBg);
		paintRipple(p, 0, 0);

		const auto top = _st.itemPadding.top();
		const auto baseline = top + _st.itemStyle.font->ascent;
		auto rightEdge = width() - _st.itemPadding.right();
		if (isCurrent()) {
			const auto checkTop = top
				+ (_st.itemStyle.font->height - kBoldCheckSize) / 2;
			PaintBoldCheck(
				p,
				rightEdge - kBoldCheckSize,
				checkTop,
				selected ? _st.itemFgOver : _st.itemFg);
			rightEdge -= kBoldCheckSize + 12;

			p.setFont(st::mimicryMenuEditFont);
			p.setPen(_editHover ? _st.itemFg : st::windowSubTextFg);
			const auto editWidth = st::mimicryMenuEditFont->width(u"Edit"_q);
			const auto editBaseline = top
				+ (_st.itemStyle.font->height
					- st::mimicryMenuEditFont->height) / 2
				+ st::mimicryMenuEditFont->ascent;
			p.drawText(QPoint(rightEdge - editWidth, editBaseline), u"Edit"_q);
			rightEdge -= editWidth + 12;
		}
		p.setFont(_st.itemStyle.font);
		p.setPen(selected ? _st.itemFgOver : _st.itemFg);
		const auto effort = _effort ? _effort() : QString();
		const auto effortWidth = effort.isEmpty()
			? 0
			: (st::mimicryMenuSubFont->width(mindMark() + effort) + 8);
		const auto name = _st.itemStyle.font->elided(
			_name,
			rightEdge - _st.itemPadding.left() - effortWidth);
		p.drawText(QPoint(_st.itemPadding.left(), baseline), name);
		if (!effort.isEmpty()) {
			p.setFont(st::mimicryMenuSubFont);
			p.setPen(st::windowSubTextFg);
			const auto subBaseline = top
				+ (_st.itemStyle.font->height
					- st::mimicryMenuSubFont->height) / 2
				+ st::mimicryMenuSubFont->ascent;
			p.drawText(
				QPoint(
					_st.itemPadding.left()
						+ _st.itemStyle.font->width(name)
						+ 8,
					subBaseline),
				mindMark() + effort);
		}
	}

	void mouseMoveEvent(QMouseEvent *e) override {
		const auto over = isCurrent() && editHitRect().contains(e->pos());
		if (over != _editHover) {
			_editHover = over;
			update();
		}
		Ui::Menu::ItemBase::mouseMoveEvent(e);
	}

	void mouseReleaseEvent(QMouseEvent *e) override {
		_editClicked = isCurrent() && editHitRect().contains(e->pos());
		Ui::Menu::ItemBase::mouseReleaseEvent(e);
	}

private:
	[[nodiscard]] static QString mindMark() {
		// Tiny "mind" glyph before the effort level, Cursor-style.
		return QString(QChar(0x2726)) + QChar(0x2009);
	}
	[[nodiscard]] QRect editHitRect() const {
		// The painted "Edit" plus generous slop so it is easy to hit;
		// mirrors the geometry walked in paintEvent.
		const auto editWidth = st::mimicryMenuEditFont->width(u"Edit"_q);
		const auto editRight = width()
			- _st.itemPadding.right()
			- kBoldCheckSize
			- 12;
		return QRect(editRight - editWidth - 10, 0, editWidth + 20, height());
	}

	[[nodiscard]] bool isCurrent() const {
		return _current && _current();
	}

	const style::Menu &_st;
	const QString _name;
	const Fn<QString()> _effort;
	const Fn<bool()> _current;
	const not_null<QAction*> _action;
	bool _editHover = false;
	bool _editClicked = false;

};

// One option row of the knobs menu: text flush left, checkmark flush
// right while this option is the active one. The active state is a live
// getter (not a snapshot) — picking an option keeps the menu open and
// just repaints, so several knobs can be adjusted in one visit.
class OptionRowItem final : public Ui::Menu::ItemBase {
public:
	OptionRowItem(
		not_null<Ui::Menu::Menu*> parent,
		const style::Menu &st,
		const QString &text,
		Fn<bool()> active)
	: Ui::Menu::ItemBase(parent, st)
	, _st(st)
	, _text(text)
	, _active(std::move(active))
	, _action(Ui::CreateChild<QAction>(parent.get())) {
		enableMouseSelecting();
		setPreventClose(true);
		setMinWidth(_st.itemPadding.left()
			+ _st.itemStyle.font->width(_text)
			+ 24
			+ kBoldCheckSize
			+ _st.itemPadding.right());
		parent->widthValue() | rpl::on_next([=](int width) {
			resize(width, contentHeight());
		}, lifetime());
	}

	not_null<QAction*> action() const override {
		return _action;
	}
	bool isEnabled() const override {
		return true;
	}

protected:
	int contentHeight() const override {
		return _st.itemPadding.top()
			+ _st.itemStyle.font->height
			+ _st.itemPadding.bottom();
	}

	void paintEvent(QPaintEvent*) override {
		auto p = QPainter(this);
		const auto selected = isSelected();
		p.fillRect(rect(), selected ? _st.itemBgOver : _st.itemBg);
		paintRipple(p, 0, 0);

		const auto top = _st.itemPadding.top();
		const auto baseline = top + _st.itemStyle.font->ascent;
		p.setFont(_st.itemStyle.font);
		p.setPen(selected ? _st.itemFgOver : _st.itemFg);
		p.drawText(
			QPoint(_st.itemPadding.left(), baseline),
			_st.itemStyle.font->elided(
				_text,
				width()
					- _st.itemPadding.left()
					- _st.itemPadding.right()
					- kBoldCheckSize
					- 12));
		if (_active && _active()) {
			const auto checkTop = top
				+ (_st.itemStyle.font->height - kBoldCheckSize) / 2;
			PaintBoldCheck(
				p,
				width() - _st.itemPadding.right() - kBoldCheckSize,
				checkTop,
				selected ? _st.itemFgOver : _st.itemFg);
		}
	}

private:
	const style::Menu &_st;
	const QString _text;
	const Fn<bool()> _active;
	const not_null<QAction*> _action;

};

// A switch row of the knobs menu: text flush left, an animated toggle
// flush right. Stays open on click like the option rows.
class ToggleRowItem final : public Ui::Menu::ItemBase {
public:
	ToggleRowItem(
		not_null<Ui::Menu::Menu*> parent,
		const style::Menu &st,
		const QString &text,
		bool checked)
	: Ui::Menu::ItemBase(parent, st)
	, _st(st)
	, _text(text)
	, _toggle(
		std::make_unique<Ui::ToggleView>(
			_st.itemToggle,
			checked,
			[=] { update(); }))
	, _action(Ui::CreateChild<QAction>(parent.get())) {
		enableMouseSelecting();
		setPreventClose(true);
		setMinWidth(_st.itemPadding.left()
			+ _st.itemStyle.font->width(_text)
			+ 24
			+ _toggle->getSize().width()
			+ _st.itemPadding.right());
		parent->widthValue() | rpl::on_next([=](int width) {
			resize(width, contentHeight());
		}, lifetime());
	}

	void toggle() {
		_toggle->setChecked(!_toggle->checked(), anim::type::normal);
	}
	[[nodiscard]] bool checked() const {
		return _toggle->checked();
	}

	not_null<QAction*> action() const override {
		return _action;
	}
	bool isEnabled() const override {
		return true;
	}

protected:
	int contentHeight() const override {
		return _st.itemPadding.top()
			+ std::max(
				_st.itemStyle.font->height,
				_toggle->getSize().height())
			+ _st.itemPadding.bottom();
	}

	void paintEvent(QPaintEvent*) override {
		auto p = QPainter(this);
		const auto selected = isSelected();
		p.fillRect(rect(), selected ? _st.itemBgOver : _st.itemBg);
		paintRipple(p, 0, 0);

		p.setFont(_st.itemStyle.font);
		p.setPen(selected ? _st.itemFgOver : _st.itemFg);
		const auto textTop = (height() - _st.itemStyle.font->height) / 2;
		p.drawText(
			QPoint(
				_st.itemPadding.left(),
				textTop + _st.itemStyle.font->ascent),
			_text);

		const auto size = _toggle->getSize();
		_toggle->paint(
			p,
			width() - _st.itemPadding.right() - size.width(),
			(height() - size.height()) / 2,
			width());
	}

private:
	const style::Menu &_st;
	const QString _text;
	std::unique_ptr<Ui::ToggleView> _toggle;
	const not_null<QAction*> _action;

};

// Quiet footer action row ("Add models" with a chevron) — dim until
// hovered, like a link.
class MenuLinkRowItem final : public Ui::Menu::ItemBase {
public:
	MenuLinkRowItem(
		not_null<Ui::Menu::Menu*> parent,
		const style::Menu &st,
		const QString &text)
	: Ui::Menu::ItemBase(parent, st)
	, _st(st)
	, _text(text)
	, _action(Ui::CreateChild<QAction>(parent.get())) {
		enableMouseSelecting();
		setMinWidth(_st.itemPadding.left()
			+ _st.itemStyle.font->width(_text)
			+ 24
			+ _st.itemStyle.font->width(chevron())
			+ _st.itemPadding.right());
		parent->widthValue() | rpl::on_next([=](int width) {
			resize(width, contentHeight());
		}, lifetime());
	}

	not_null<QAction*> action() const override {
		return _action;
	}
	bool isEnabled() const override {
		return true;
	}

protected:
	int contentHeight() const override {
		return _st.itemPadding.top()
			+ _st.itemStyle.font->height
			+ _st.itemPadding.bottom();
	}

	void paintEvent(QPaintEvent*) override {
		auto p = QPainter(this);
		const auto selected = isSelected();
		p.fillRect(rect(), selected ? _st.itemBgOver : _st.itemBg);
		paintRipple(p, 0, 0);

		const auto baseline = _st.itemPadding.top()
			+ _st.itemStyle.font->ascent;
		p.setFont(_st.itemStyle.font);
		p.setPen(selected ? _st.itemFg : st::windowSubTextFg);
		p.drawText(QPoint(_st.itemPadding.left(), baseline), _text);
		p.drawText(
			QPoint(
				width()
					- _st.itemPadding.right()
					- _st.itemStyle.font->width(chevron()),
				baseline),
			chevron());
	}

private:
	[[nodiscard]] static QString chevron() {
		return QString(QChar(0x203A));
	}

	const style::Menu &_st;
	const QString _text;
	const not_null<QAction*> _action;

};

// Non-interactive dim caption row ("CONTEXT" / "SPEED" / "EFFORT").
class MenuSectionItem final : public Ui::Menu::ItemBase {
public:
	MenuSectionItem(
		not_null<Ui::Menu::Menu*> parent,
		const style::Menu &st,
		const QString &title)
	: Ui::Menu::ItemBase(parent, st)
	, _st(st)
	, _title(title)
	, _action(Ui::CreateChild<QAction>(parent.get())) {
		_action->setDisabled(true);
		setMinWidth(_st.itemPadding.left()
			+ st::mimicryMenuSectionFont->width(_title)
			+ _st.itemPadding.right());
		parent->widthValue() | rpl::on_next([=](int width) {
			resize(width, contentHeight());
		}, lifetime());
	}

	not_null<QAction*> action() const override {
		return _action;
	}
	bool isEnabled() const override {
		return false;
	}

protected:
	int contentHeight() const override {
		return 8 + st::mimicryMenuSectionFont->height + 3;
	}

	void paintEvent(QPaintEvent*) override {
		auto p = QPainter(this);
		p.fillRect(rect(), _st.itemBg);
		p.setFont(st::mimicryMenuSectionFont);
		p.setPen(st::windowSubTextFg);
		p.drawText(
			QPoint(
				_st.itemPadding.left(),
				8 + st::mimicryMenuSectionFont->ascent),
			_title.toUpper());
	}

private:
	const style::Menu &_st;
	const QString _title;
	const not_null<QAction*> _action;

};

} // namespace

void Sidebar::showModelMenu() {
	closeModelMenus();

	struct ModelDef {
		QString name;
		QString id;
		bool hasEffort = false;
		QString effortDefault;
	};

	auto allModels = std::vector<ModelDef>();
	const auto raw = Core::App().settings().mimicryAvailableModels();
	if (!raw.isEmpty()) {
		const auto doc = QJsonDocument::fromJson(raw.toUtf8());
		for (const auto &v : doc.array()) {
			const auto obj = v.toObject();
			allModels.push_back({
				obj[u"name"_q].toString(),
				obj[u"id"_q].toString(),
				!obj[u"effort"_q].toArray().isEmpty(),
				obj[u"effort_default"_q].toString(),
			});
		}
	}
	if (allModels.empty()) {
		allModels.push_back({u"GPT-4o mini"_q, u"gpt-4o-mini"_q, false, QString()});
	}

	const auto favIds = Core::App().settings().mimicryFavoriteModels();

	std::vector<ModelDef> models;
	if (favIds.isEmpty()) {
		models.push_back({u"GPT-4o mini"_q, u"gpt-4o-mini"_q, false, QString()});
	} else {
		for (const auto &m : allModels) {
			if (favIds.contains(m.id)) {
				models.push_back(m);
			}
		}
		if (models.empty()) {
			models.push_back({u"GPT-4o mini"_q, u"gpt-4o-mini"_q, false, QString()});
		}
	}

	// One prefs snapshot shared by every row's live getter for the whole
	// overlay session — rows repaint from it, never from disk.
	_overlayPrefs = std::make_shared<QJsonObject>(LoadModelPrefs());

	const auto host = window();

	// Backdrop over the whole main window: clicking anywhere outside the
	// panels (or Escape) closes the overlay; panels above stay clickable.
	// The backdrop deliberately takes NO focus — stealing it from the input
	// repaints half the window in unfocused style (a visible flash) every
	// time the overlay closes. Escape is handled by the app-wide filter.
	_menuBackdrop = Ui::CreateChild<Ui::RpWidget>(host);
	_menuBackdrop->setGeometry(host->rect());
	_menuBackdrop->show();
	_menuBackdrop->raise();
	_menuBackdrop->events() | rpl::on_next([=](not_null<QEvent*> e) {
		if (e->type() == QEvent::MouseButtonPress) {
			crl::on_main(this, [=] { closeModelMenus(); });
		}
	}, _menuBackdrop->lifetime());

	const auto [panel, menu] = CreateMenuPanel(host);
	_modelPanel = panel;
	_modelPanelMenu = menu;

	const auto prefs = _overlayPrefs;
	for (const auto &m : models) {
		const auto name = m.name;
		const auto apiId = m.id;
		const auto effortDefault = m.effortDefault;
		auto effortGetter = m.hasEffort
			? Fn<QString()>([prefs, apiId, effortDefault] {
				const auto picked
					= (*prefs)[apiId].toObject()[u"effort"_q].toString();
				return picked.isEmpty() ? effortDefault : picked;
			})
			: Fn<QString()>(nullptr);
		auto item = base::make_unique_q<ModelRowItem>(
			menu,
			st::mimicryPopupMenu.menu,
			name,
			std::move(effortGetter),
			[this, apiId] { return _selectedModelId == apiId; });
		const auto rawItem = item.get();
		rawItem->setActionTriggered([=] {
			if (rawItem->editClicked()) {
				// The knobs panel opens BESIDE this one; both stay live.
				showModelEditMenu();
				return;
			}
			// Selecting keeps the overlay up — picking a model and then
			// tuning its knobs is one flow; clicking elsewhere closes.
			_selectedModel = name;
			_selectedModelId = apiId;
			_modelLabel->setText(name);
			saveSettings();
			updateLayout();
			refreshOverlayRows();
			// New model → re-preview the base (system prompt differs).
			_previewSystem = 0;
			_previewPerception = 0;
			scheduleContextPreview();
			refreshContextEstimate();
			if (_editPanel) {
				// The knobs panel follows the newly selected model.
				showModelEditMenu();
			}
		});
		menu->addAction(std::move(item));
	}

	// Footer: manage which models the list shows at all.
	menu->addSeparator();
	{
		auto add = base::make_unique_q<MenuLinkRowItem>(
			menu,
			st::mimicryPopupMenu.menu,
			u"Add models"_q);
		add->setActionTriggered([this] {
			if (_historyWidget) {
				const auto controller = _historyWidget->controller();
				closeModelMenus();
				Mimicry::Context::ShowModelsBox(controller);
			} else {
				closeModelMenus();
			}
		});
		menu->addAction(std::move(add));
	}

	// Anchor above the input box, clamped into the window.
	const auto inputTopLeft = mapTo(host, _inputBoxRect.topLeft());
	_modelPanel->move(
		std::max(8, std::min(
			inputTopLeft.x() + 4,
			host->width() - _modelPanel->width() - 8)),
		std::max(8, inputTopLeft.y() - 6 - _modelPanel->height()));
	_modelPanel->raise();

	const auto oldRaw = raw;
	Mimicry::Context::SyncModels([this, oldRaw](bool ok) {
		if (!ok) return;
		crl::on_main(this, [this, oldRaw] {
			if (!_menuBackdrop) return;
			if (Core::App().settings().mimicryAvailableModels() == oldRaw) return;
			const auto editWasOpen = (_editPanel != nullptr);
			showModelMenu();
			if (editWasOpen) {
				showModelEditMenu();
			}
		});
	});
}

void Sidebar::closeModelMenus() {
	const auto backdrop = _menuBackdrop;
	const auto modelPanel = _modelPanel;
	const auto editPanel = _editPanel;
	_menuBackdrop = nullptr;
	_modelPanel = nullptr;
	_modelPanelMenu = nullptr;
	_editPanel = nullptr;
	_editPanelMenu = nullptr;
	_overlayPrefs = nullptr;
	if (!backdrop && !modelPanel && !editPanel) {
		return;
	}
	// Hide instantly, delete on the next loop turn — callers include the
	// panels' own click handlers, which must not free themselves mid-event.
	if (backdrop) backdrop->hide();
	if (modelPanel) modelPanel->hide();
	if (editPanel) editPanel->hide();
	crl::on_main(this, [=] {
		delete editPanel;
		delete modelPanel;
		delete backdrop;
	});
}

void Sidebar::refreshOverlayRows() {
	const auto refresh = [](Ui::Menu::Menu *menu) {
		if (!menu) {
			return;
		}
		for (const auto child : menu->children()) {
			if (const auto widget = qobject_cast<QWidget*>(child)) {
				widget->update();
			}
		}
	};
	refresh(_modelPanelMenu);
	refresh(_editPanelMenu);
}

QJsonObject Sidebar::metaForModel(const QString &id) const {
	const auto raw = Core::App().settings().mimicryAvailableModels();
	if (!raw.isEmpty()) {
		const auto doc = QJsonDocument::fromJson(raw.toUtf8());
		for (const auto &v : doc.array()) {
			const auto obj = v.toObject();
			if (obj[u"id"_q].toString() == id) {
				return obj;
			}
		}
	}
	return QJsonObject();
}

QJsonObject Sidebar::prefsForModel(const QString &id) const {
	return LoadModelPrefs()[id].toObject();
}

void Sidebar::saveModelPref(const QString &id, const QString &key, const QString &value) {
	auto all = LoadModelPrefs();
	auto prefs = all[id].toObject();
	prefs[key] = value;
	all[id] = prefs;
	StoreModelPrefs(all);
}

void Sidebar::showModelEditMenu() {
	const auto meta = metaForModel(_selectedModelId);
	if (meta.isEmpty()) {
		// Metadata not synced yet — fetch, then reopen, so the dropdown
		// always shows exactly what the server says this model supports.
		Mimicry::Context::SyncModels([this](bool ok) {
			if (!ok) return;
			crl::on_main(this, [this] {
				if (!metaForModel(_selectedModelId).isEmpty()) {
					showModelEditMenu();
				}
			});
		});
		return;
	}

	// The overlay (backdrop + model list) must already be up: the knobs
	// panel is its second, side-by-side layer.
	if (!_menuBackdrop || !_modelPanel || !_overlayPrefs) {
		return;
	}

	// Replace a previous knobs panel (e.g. after re-clicking Edit).
	if (const auto old = _editPanel) {
		_editPanel = nullptr;
		_editPanelMenu = nullptr;
		old->hide();
		crl::on_main(this, [=] { delete old; });
	}

	const auto modelId = _selectedModelId;
	const auto prefs = _overlayPrefs;
	const auto pref = [prefs, modelId](const QString &key) {
		return (*prefs)[modelId].toObject()[key].toString();
	};

	const auto window = qint64(meta[u"context_window"_q].toDouble());
	auto regular = qint64(meta[u"regular_limit"_q].toDouble());
	auto fast = qint64(meta[u"fast_limit"_q].toDouble());
	if (regular <= 0) regular = (window > 0) ? window : 128000;
	if (fast <= 0) fast = (regular / 3 > 32000) ? (regular / 3) : qint64(32000);
	const auto speedSupported = meta[u"speed"_q].toBool();
	const auto effortOptions = meta[u"effort"_q].toArray();
	const auto effortDefault = meta[u"effort_default"_q].toString();

	const auto host = this->window();
	const auto [panel, menu] = CreateMenuPanel(host);
	_editPanel = panel;
	_editPanelMenu = menu;

	const auto addSection = [&](const QString &title) {
		menu->addAction(base::make_unique_q<MenuSectionItem>(
			menu,
			st::mimicryPopupMenu.menu,
			title));
	};
	const auto setPref = [this, modelId, prefs](
			const QString &key,
			const QString &value) {
		saveModelPref(modelId, key, value);
		auto sub = (*prefs)[modelId].toObject();
		sub[key] = value;
		(*prefs)[modelId] = sub;
		// Both layers repaint from the shared state: checkmarks here, the
		// dimmed effort label on the model row beside. The ring follows
		// immediately too — context width changes the limit (and the fast
		// width can change the system-prompt budget, so re-preview).
		refreshOverlayRows();
		scheduleContextPreview();
		refreshContextEstimate();
	};
	const auto addOption = [&](
			const QString &text,
			Fn<bool()> active,
			Fn<void()> callback) {
		auto item = base::make_unique_q<OptionRowItem>(
			menu,
			st::mimicryPopupMenu.menu,
			text,
			std::move(active));
		item->setActionTriggered(std::move(callback));
		menu->addAction(std::move(item));
	};

	addSection(u"Context"_q);
	addOption(
		u"Regular · "_q + FormatTokens(regular),
		[pref] { return pref(u"width"_q) != u"fast"_q; },
		[=] { setPref(u"width"_q, u"regular"_q); });
	addOption(
		u"Fast · "_q + FormatTokens(fast),
		[pref] { return pref(u"width"_q) == u"fast"_q; },
		[=] { setPref(u"width"_q, u"fast"_q); });
	if (speedSupported) {
		menu->addSeparator();
		addSection(u"Speed"_q);
		auto toggleItem = base::make_unique_q<ToggleRowItem>(
			menu,
			st::mimicryPopupMenu.menu,
			u"Fast"_q,
			pref(u"speed"_q) == u"fast"_q);
		const auto rawToggle = toggleItem.get();
		rawToggle->setActionTriggered([=] {
			rawToggle->toggle();
			setPref(
				u"speed"_q,
				rawToggle->checked() ? u"fast"_q : u"regular"_q);
		});
		menu->addAction(std::move(toggleItem));
	}
	if (!effortOptions.isEmpty()) {
		menu->addSeparator();
		addSection(u"Effort"_q);
		const auto effective = [pref, effortDefault] {
			const auto value = pref(u"effort"_q);
			return value.isEmpty() ? effortDefault : value;
		};
		for (const auto &option : effortOptions) {
			const auto value = option.toString();
			if (value.isEmpty()) {
				continue;
			}
			addOption(
				value,
				[=] { return effective() == value; },
				[=] { setPref(u"effort"_q, value); });
		}
	}

	// Beside the model list, bottoms aligned; flip to its left side when
	// the window edge is too close.
	auto x = _modelPanel->x() + _modelPanel->width() + 8;
	if (x + _editPanel->width() > host->width() - 8) {
		x = std::max(8, _modelPanel->x() - 8 - _editPanel->width());
	}
	_editPanel->move(
		x,
		std::max(
			8,
			_modelPanel->y() + _modelPanel->height() - _editPanel->height()));
	_editPanel->raise();
}

void Sidebar::updateContextMeter(qint64 used, qint64 limit) {
	if (!_contextMeterLabel || limit <= 0 || used < 0) {
		return;
	}
	// The ring carries the signal most of the time; the textual percent
	// only appears once the window is actually filling up.
	const auto pct = 100.0 * double(used) / double(limit);
	if (pct >= 75.) {
		_contextMeterLabel->setText(QString::number(int(pct + 0.5)) + u"%"_q);
		if (_contextMeterLabel->isHidden()) {
			_contextMeterLabel->show();
		}
	} else if (!_contextMeterLabel->isHidden()) {
		_contextMeterLabel->hide();
	}
	updateLayout();
}

qint64 Sidebar::baseSystemTokens() const {
	// System-prompt weight for the meter: the live server preview for the
	// current model when we have it, else the per-model value learned from a
	// past real breakdown, else a cold-start guess.
	if (_previewSystem > 0) {
		return _previewSystem;
	}
	const auto learned = qint64(LoadModelPrefs()[u"_baseline_system"_q].toDouble());
	return (learned > 0) ? learned : kBaselineContextTokens;
}

qint64 Sidebar::basePerceptionTokens() const {
	// Perception weight: the live server preview reflects the CURRENT open
	// Telegram chat's profile (which lives server-side); the learned value is
	// only a chat-agnostic fallback until a preview lands.
	if (_previewSystem > 0) {
		return _previewPerception;
	}
	return qint64(LoadModelPrefs()[u"_baseline_perception"_q].toDouble());
}

qint64 Sidebar::estimateContextTokens() const {
	// Client-side bridge until the server reports the provider's own count
	// for this chat. The base (system prompt + perception) is server-truth
	// via context.preview; only the conversation is estimated locally — the
	// same script-aware heuristic token_service uses (~3.8 chars/token for
	// ASCII, ~2 for non-Latin). Prompts never reach the client.
	auto ascii = 0.;
	auto other = 0.;
	for (const auto &entry : _contextLog) {
		for (const auto ch : entry.second) {
			if (ch.unicode() < 128) {
				ascii += 1.;
			} else {
				other += 1.;
			}
		}
	}
	return baseSystemTokens() + basePerceptionTokens()
		+ qint64(ascii / 3.8 + other / 2.0);
}

void Sidebar::fillChatContext(QJsonObject &body) {
	// The open TELEGRAM chat's identity — shared by chat.send and the
	// context.preview RPC so both describe the same situation.
	body[u"chat_id"_q] = static_cast<double>(currentChatId());
	body[u"chat_title"_q] = currentChatName();
	body[u"user_name"_q] = currentUserName();
	body[u"user_info"_q] = currentUserDisplay();
	QString chatType;
	QString chatRole;
	int totalMembers = 0;
	if (_historyWidget && _historyWidget->history()) {
		const auto peer = _historyWidget->history()->peer.get();
		if (const auto user = peer->asUser()) {
			chatType = u"private"_q;
			if (user->isSelf()) chatRole = u"self"_q;
			else if (user->isBot()) chatRole = u"bot"_q;
			else if (user->isContact()) chatRole = u"contact"_q;
			else chatRole = u"user"_q;
		} else if (const auto chat = peer->asChat()) {
			chatType = u"group"_q;
			chatRole = chat->amCreator() ? u"creator"_q : chat->hasAdminRights() ? u"admin"_q : u"member"_q;
			totalMembers = (chat->count > 0) ? int(chat->count) : 0;
		} else if (const auto channel = peer->asChannel()) {
			chatType = channel->isMegagroup() ? u"group"_q : u"channel"_q;
			chatRole = channel->amCreator() ? u"creator"_q : channel->hasAdminRights() ? u"admin"_q : u"member"_q;
			totalMembers = channel->membersCountKnown() ? int(channel->membersCount()) : 0;
		}
	}
	if (!chatType.isEmpty()) body[u"chat_type"_q] = chatType;
	if (!chatRole.isEmpty()) body[u"chat_role"_q] = chatRole;
	if (totalMembers > 0) body[u"total_members"_q] = totalMembers;
}

void Sidebar::scheduleContextPreview() {
	// Debounce: switching the open Telegram chat can fire this rapidly.
	_ctxPreviewTimer.callOnce(150);
}

void Sidebar::requestContextPreview() {
	QJsonObject params;
	params[u"account_id"_q] = static_cast<double>(
		(_accountId != 0) ? _accountId : Context::ActiveAccount());
	params[u"model"_q] = _selectedModelId;
	fillChatContext(params);
	const auto chatAtRequest = currentChatId();
	QPointer<Sidebar> weak(this);
	Mimicry::Rpc::Call(u"context.preview"_q, params,
		[weak, chatAtRequest](QJsonValue result, QString error) {
			if (!weak) return;
			if (!error.isEmpty() || !result.isObject()) return;
			// Drop a stale reply if the open chat changed while in flight.
			if (weak->currentChatId() != chatAtRequest) return;
			const auto obj = result.toObject();
			weak->_previewSystem = qint64(obj[u"system_prompt"_q].toDouble());
			weak->_previewPerception = qint64(obj[u"perception"_q].toDouble());
			if (!weak->_ctxReal) {
				weak->refreshContextEstimate();
			}
		});
}

qint64 Sidebar::limitForCurrentModel() const {
	const auto meta = metaForModel(_selectedModelId);
	const auto window = qint64(meta[u"context_window"_q].toDouble());
	const auto prefs = prefsForModel(_selectedModelId);
	auto limit = (prefs[u"width"_q].toString() == u"fast"_q)
		? qint64(meta[u"fast_limit"_q].toDouble())
		: qint64(meta[u"regular_limit"_q].toDouble());
	if (limit <= 0) {
		limit = (window > 0) ? window : 128000;
	}
	return limit;
}

void Sidebar::refreshContextEstimate() {
	_ctxLimit = limitForCurrentModel();
	if (!_ctxReal) {
		_ctxUsed = estimateContextTokens();
		_ctxBreakdown = QJsonArray();
	}
	updateContextMeter(_ctxUsed, _ctxLimit);
	if (_contextRing) {
		_contextRing->update();
	}
	if (_usagePanel) {
		showUsagePanel();
	}
}

void Sidebar::showRingTip() {
	hideRingTip();
	if (!_contextRing) {
		return;
	}
	const auto host = window();
	const auto text = (_ctxLimit > 0 && _ctxUsed > 0)
		? (QString::number(100.0 * double(_ctxUsed) / double(_ctxLimit), 'f', 1)
			+ u"% · "_q + FormatTokens(_ctxUsed)
			+ u" / "_q + FormatTokens(_ctxLimit))
		: u"Context usage"_q;
	const auto tipWidth = st::mimicryMenuSubFont->width(text) + 16;
	const auto tipHeight = st::mimicryMenuSubFont->height + 10;
	_ringTip = Ui::CreateChild<Ui::RpWidget>(host);
	_ringTip->resize(tipWidth, tipHeight);
	_ringTip->setAttribute(Qt::WA_TransparentForMouseEvents, true);
	const auto tip = _ringTip;
	tip->paintRequest() | rpl::on_next([tip, text](QRect) {
		auto p = QPainter(tip);
		p.setRenderHint(QPainter::Antialiasing, true);
		auto pen = QPen(st::shadowFg->c);
		pen.setWidthF(1.);
		p.setPen(pen);
		p.setBrush(st::windowBg);
		p.drawRoundedRect(
			QRectF(tip->rect()).adjusted(0.5, 0.5, -0.5, -0.5),
			6.,
			6.);
		p.setFont(st::mimicryMenuSubFont);
		p.setPen(st::windowFg);
		p.drawText(QPoint(8, 5 + st::mimicryMenuSubFont->ascent), text);
	}, tip->lifetime());
	const auto ringTopLeft = _contextRing->mapTo(host, QPoint(0, 0));
	auto x = ringTopLeft.x() + _contextRing->width() / 2 - tipWidth / 2;
	x = std::max(4, std::min(x, host->width() - tipWidth - 4));
	tip->move(x, std::max(4, ringTopLeft.y() - 6 - tipHeight));
	tip->show();
	tip->raise();
}

void Sidebar::hideRingTip() {
	const auto tip = _ringTip;
	_ringTip = nullptr;
	if (!tip) {
		return;
	}
	tip->hide();
	crl::on_main(this, [=] { delete tip; });
}

void Sidebar::showUsagePanel() {
	closeUsagePanel();
	if (_ctxLimit <= 0) {
		return;
	}
	if (_ctxBreakdown.isEmpty()) {
		// Estimate-only state (no job ran in this chat yet). Use the SAME
		// labels the server breakdown uses — System prompt / Perception /
		// Conversation — from the server-previewed (or learned) base weights,
		// so a chat with no job and a chat with one never disagree on names,
		// and Perception reflects the open Telegram chat.
		const auto sysTokens = baseSystemTokens();
		const auto perceptTokens = basePerceptionTokens();
		const auto addRow = [&](QJsonArray &rows, const QString &label, qint64 v) {
			if (v <= 0) return;
			auto row = QJsonObject();
			row[u"label"_q] = label;
			row[u"tokens"_q] = double(v);
			rows.append(row);
		};
		auto rows = QJsonArray();
		addRow(rows, u"System prompt"_q, std::min<qint64>(_ctxUsed, sysTokens));
		addRow(rows, u"Perception"_q, perceptTokens);
		addRow(rows, u"Conversation"_q, _ctxUsed - sysTokens - perceptTokens);
		_ctxBreakdown = rows;
	}
	const auto host = window();

	_usageBackdrop = Ui::CreateChild<Ui::RpWidget>(host);
	_usageBackdrop->setGeometry(host->rect());
	_usageBackdrop->show();
	_usageBackdrop->raise();
	_usageBackdrop->events() | rpl::on_next([this](not_null<QEvent*> e) {
		if (e->type() == QEvent::MouseButtonPress) {
			crl::on_main(this, [=] { closeUsagePanel(); });
		}
	}, _usageBackdrop->lifetime());

	constexpr auto kPad = 14;
	constexpr auto kRowHeight = 22;
	const auto rows = int(_ctxBreakdown.size());
	const auto panelWidth = std::min(320, host->width() - 16);
	const auto panelHeight = kPad
		+ 20            // title
		+ 24            // pct + totals
		+ 10            // bar
		+ 10            // gap
		+ rows * kRowHeight
		+ kPad;

	_usagePanel = Ui::CreateChild<Ui::RpWidget>(host);
	_usagePanel->resize(panelWidth, panelHeight);
	_usagePanel->paintRequest() | rpl::on_next([this](QRect) {
		const auto panel = _usagePanel;
		if (!panel) {
			return;
		}
		auto p = QPainter(panel);
		p.setRenderHint(QPainter::Antialiasing, true);

		auto border = QPen(st::shadowFg->c);
		border.setWidthF(1.);
		p.setPen(border);
		p.setBrush(st::windowBg);
		p.drawRoundedRect(
			QRectF(panel->rect()).adjusted(0.5, 0.5, -0.5, -0.5),
			10.,
			10.);

		constexpr auto kPadIn = 14;
		constexpr auto kRowH = 22;
		auto y = kPadIn;

		p.setFont(st::semiboldFont);
		p.setPen(st::windowFg);
		p.drawText(
			QPoint(kPadIn, y + st::semiboldFont->ascent),
			u"Context Usage"_q);
		y += 20;

		const auto pct = 100.0 * double(_ctxUsed) / double(_ctxLimit);
		p.drawText(
			QPoint(kPadIn, y + st::semiboldFont->ascent),
			QString::number(int(pct + 0.5)) + u"% Full"_q);
		p.setFont(st::mimicryMenuSubFont);
		p.setPen(st::windowSubTextFg);
		const auto totals = u"~"_q + FormatTokens(_ctxUsed)
			+ u" / "_q + FormatTokens(_ctxLimit) + u" Tokens"_q;
		p.drawText(
			QPoint(
				panel->width() - kPadIn
					- st::mimicryMenuSubFont->width(totals),
				y + st::semiboldFont->ascent),
			totals);
		y += 24;

		// Segmented fill bar over a dim full-width track.
		const auto bar = QRectF(
			kPadIn,
			y,
			panel->width() - kPadIn * 2,
			6.);
		auto track = st::windowSubTextFg->c;
		track.setAlphaF(0.25);
		p.setPen(Qt::NoPen);
		p.setBrush(track);
		p.drawRoundedRect(bar, 3., 3.);
		auto x = bar.x();
		for (auto i = 0; i < _ctxBreakdown.size(); ++i) {
			const auto tokens
				= _ctxBreakdown[i].toObject()[u"tokens"_q].toDouble();
			const auto w = bar.width() * tokens / double(_ctxLimit);
			if (w <= 0.5) {
				continue;
			}
			p.setBrush(kCategoryColors[i % kCategoryColorCount]);
			p.drawRoundedRect(QRectF(x, bar.y(), w, bar.height()), 2., 2.);
			x += w + 1.;
		}
		y += 10 + 10;

		// Legend: color chip, label, right-aligned token count.
		const auto rowFont = st::mimicryMenu.itemStyle.font;
		for (auto i = 0; i < _ctxBreakdown.size(); ++i) {
			const auto entry = _ctxBreakdown[i].toObject();
			p.setPen(Qt::NoPen);
			p.setBrush(kCategoryColors[i % kCategoryColorCount]);
			p.drawRoundedRect(QRectF(kPadIn, y + 6, 10., 10.), 2.5, 2.5);
			p.setFont(rowFont);
			p.setPen(st::windowFg);
			p.drawText(
				QPoint(
					kPadIn + 18,
					y + (kRowH - rowFont->height) / 2 + rowFont->ascent),
				entry[u"label"_q].toString());
			const auto value = FormatTokens(
				qint64(entry[u"tokens"_q].toDouble()));
			p.setFont(st::mimicryMenuSubFont);
			p.setPen(st::windowSubTextFg);
			p.drawText(
				QPoint(
					panel->width() - kPadIn
						- st::mimicryMenuSubFont->width(value),
					y + (kRowH - st::mimicryMenuSubFont->height) / 2
						+ st::mimicryMenuSubFont->ascent),
				value);
			y += kRowH;
		}
	}, _usagePanel->lifetime());

	// Above the input box, right-aligned to its edge.
	const auto inputTopLeft = mapTo(host, _inputBoxRect.topLeft());
	auto x = inputTopLeft.x() + _inputBoxRect.width() - panelWidth;
	x = std::max(8, std::min(x, host->width() - panelWidth - 8));
	_usagePanel->move(
		x,
		std::max(8, inputTopLeft.y() - 6 - panelHeight));
	_usagePanel->show();
	_usagePanel->raise();
}

void Sidebar::closeUsagePanel() {
	const auto backdrop = _usageBackdrop;
	const auto panel = _usagePanel;
	_usageBackdrop = nullptr;
	_usagePanel = nullptr;
	if (!backdrop && !panel) {
		return;
	}
	if (backdrop) backdrop->hide();
	if (panel) panel->hide();
	crl::on_main(this, [=] {
		delete panel;
		delete backdrop;
	});
}

void Sidebar::onNewChat() {
	if (!_currentChatId.isEmpty()) {
		_chatDrafts[_currentChatId] = _input->getLastText();
	}
	saveCurrentChat();
	detachToBackground();

	_messageQueue.clear();
	updateQueueLabel();
	_mimicryChatId++;
	_lastUserBubble = nullptr;
	_loading = false;
	toggleStopMode(false);
	if (_stickyPromptBox) _stickyPromptBox->hide();
	if (_contextMeterLabel) _contextMeterLabel->hide();
	closeUsagePanel();
	_ctxReal = false;
	clearLog();
	refreshContextEstimate();
	_input->clear();

	const auto newId = ChatStorage::CreateChat(u"New chat"_q);
	_currentChatId = newId;

	ChatMeta meta;
	meta.id = newId;
	meta.name = u"New chat"_q;
	meta.createdAt = QDateTime::currentSecsSinceEpoch();
	meta.lastOpened = meta.createdAt;
	meta.pinned = false;
	_chatIndex.prepend(meta);
	ChatStorage::SaveIndex(_chatIndex);

	_chatNameLabel->setText(u"New chat"_q);
	_chatNamePending.clear();

	appendToLog(u"system"_q, u"New conversation started."_q);
}

void Sidebar::clearLog() {
	// Always close the inline editor before mass-unbinding — its
	// `_editingCardSlotIndex` would otherwise dangle past the
	// truncation and break the next bind cycle's hide/show logic.
	closeInlineEditor();

	// Unbind all pool slots (keep widgets alive for reuse)
	for (auto &s : _aiPool) unbindAiSlot(s);
	for (auto &s : _cardPool) unbindCardSlot(s);
	_editingCardSlotIndex = -1;

	// Clear old non-pool widgets (userCards from before virtualization, action widget, etc.)
	for (auto &c : _userCards) {
		if (c.anchor) c.anchor->deleteLater();
		if (c.card) c.card->deleteLater();
	}
	_userCards.clear();
	_lastUserBubble = nullptr;

	// Remove any non-pool children from _logInner (streaming bubbles, action widgets, etc.)
	const auto children = _logInner->children();
	for (auto *child : children) {
		if (auto *widget = qobject_cast<QWidget*>(child)) {
			if (widget == _bottomSpacer || widget == _measureBubble) continue;
			bool isPoolWidget = false;
			for (const auto &s : _aiPool) {
				if (s.bubble == widget) { isPoolWidget = true; break; }
			}
			if (!isPoolWidget) {
				for (const auto &s : _cardPool) {
					if (s.anchor == widget) { isPoolWidget = true; break; }
				}
			}
			if (!isPoolWidget) {
				widget->deleteLater();
			}
		}
	}

	_logHeight = 0;
	_totalLogHeight = 0;
	_logEntries.clear();
	_cumulativeY.clear();
	_lastPoolFirstIdx = -1;
	_lastPoolLastIdx = -1;
	_displayLog.clear();
	_contextLog.clear();
	_lastJobStartIdx = 0;
	_collapsibleThoughts.clear();
	if (_stickyPromptBox) _stickyPromptBox->hide();
	_pendingThoughtContent = nullptr;
	_activeGreps.clear();
	_actionStreamBuffer.clear();
	removeRoutingIndicator();
	removeDraftingIndicator();
	_explorationActive = false;
	_explorationTimer.cancel();
	_explorationBubble = nullptr;
	_explorationHeader = nullptr;
	_explorationChevron = nullptr;
	_explorationInner = nullptr;
	_explorationInnerHeight = 0;
	_explorationGreps = 0;
	// The wrapper widgets themselves were already removed via the
	// "non-pool children of _logInner" sweep above; we just have to
	// drop our QPointer references so a stale entry doesn't survive
	// into the next chat. Same for finished inner thoughts — their
	// bubbles lived as children of (now-deleted) wrapper inners, so
	// the QPointers will go null on their own; dropping the entries
	// keeps the click filter from iterating dead refs.
	_finishedExplorations.clear();
	_finishedInnerThoughts.clear();
	_replayActiveWrapperIdx = -1;
	_grepDotsTimer.cancel();
	_pendingThoughtText.clear();
	_expectNewThoughtBlock = false;
	_pendingThoughtClose = false;
	clearAiTurns();
	clearCrossLabelSelection();
	recountSpacer();
}

void Sidebar::sendChatRequestStream(const QString &message,
		Fn<void(const QString &)> onThought,
		Fn<void(const QString &)> onResponse,
		Fn<void()> onError,
		bool addToLog) {
	QJsonArray history;
	const auto count = _contextLog.size();
	for (auto i = 0; i < count; ++i) {
		const auto &p = _contextLog[i];
		if (i == count - 1 && p.first == u"user"_q && p.second == message) {
			continue;
		}
		QJsonObject obj;
		obj[u"role"_q] = p.first;
		obj[u"content"_q] = FilterSensitive(p.second);
		history.append(obj);
	}
	const auto filteredMessage = FilterSensitive(message);

	QJsonObject body;
	body[u"history"_q] = history;
	body[u"message"_q] = filteredMessage;
	body[u"model"_q] = _selectedModelId;
	{
		// Per-model knobs from the edit dropdown; the server validates them
		// against the same cloud metadata the dropdown was built from. With
		// no explicit pick, effort falls back to the provider's documented
		// default — what the menu shows checked is what gets sent.
		const auto prefs = prefsForModel(_selectedModelId);
		const auto width = prefs[u"width"_q].toString();
		const auto speed = prefs[u"speed"_q].toString();
		auto effort = prefs[u"effort"_q].toString();
		if (effort.isEmpty()) {
			effort = metaForModel(
				_selectedModelId)[u"effort_default"_q].toString();
		}
		body[u"context_width"_q] = width.isEmpty() ? u"regular"_q : width;
		body[u"speed_mode"_q] = speed.isEmpty() ? u"regular"_q : speed;
		body[u"effort"_q] = effort;
	}
	// Bind this chat job to THIS sidebar's own account, never the global
	// `Context::ActiveAccount()`. The global drifts when another account
	// syncs in the background or the user flips the account switcher while a
	// job is alive; sending the drifted value made the server (and every
	// grep the job issues) resolve against the wrong account's RAG store —
	// a cross-account leak (e.g. grepping account A's "Др" group from a job
	// that belongs to account B). `_accountId` is pinned in the ctor from
	// this chat's session and is the same key client storage already uses.
	const auto jobAccountId = (_accountId != 0)
		? _accountId
		: Context::ActiveAccount();
	body[u"account_id"_q] = static_cast<double>(jobAccountId);
	fillChatContext(body);

	_requestStartMs = QDateTime::currentMSecsSinceEpoch();
	Core::App().settings().incrementMimicryRequestCount();
	Core::App().saveSettingsDelayed();
	startChatRpcStream(body, onResponse, onError);
}

void Sidebar::processForegroundEvent(const QJsonObject &obj) {
	// Drop late events from a stream we already cancelled+restored.
	// The stop-while-still-planning path flips _lastGenerationAborted
	// at click time, BEFORE the server has acknowledged the cancel,
	// so a few in-flight `thought` / `text` chunks may still arrive.
	// Allowing them through would re-create the very widgets we just
	// rolled off the log. We never see "real" stream content while
	// _lastGenerationAborted is true (the next onSend resets it
	// after running its partial-cleanup path), so an early-return
	// here is safe for both the normal cancel-after-content path and
	// the new restore path.
	if (_lastGenerationAborted) return;
	if (obj.contains(u"error"_q)) {
		const auto error = obj[u"error"_q].toString();
		if (error == u"model_not_supported"_q) {
			const auto badModel = obj[u"model"_q].toString();
			appendToLog(u"system"_q, u"Model \""_q + badModel + u"\" is not supported. Choose another."_q);
			Mimicry::Context::SyncModels([this, badModel](bool ok) {
				crl::on_main(this, [this, ok, badModel] {
					if (!ok) return;
					const auto raw = Core::App().settings().mimicryAvailableModels();
					if (raw.isEmpty()) return;
					const auto doc = QJsonDocument::fromJson(raw.toUtf8());
					bool stillValid = false;
					QString firstName, firstId;
					for (const auto &v : doc.array()) {
						const auto m = v.toObject();
						const auto id = m[u"id"_q].toString();
						if (firstName.isEmpty()) {
							firstName = m[u"name"_q].toString();
							firstId = id;
						}
						if (id == _selectedModelId) {
							stillValid = true;
							break;
						}
					}
					if (!stillValid && !firstId.isEmpty()) {
						_selectedModel = firstName;
						_selectedModelId = firstId;
						if (_modelLabel) _modelLabel->setText(firstName);
						saveSettings();
						appendToLog(u"system"_q, u"Switched to "_q + firstName);
					}
				});
			});
			_loading = false;
			toggleStopMode(false);
			return;
		}
	}

	if (_errorBanner && !_errorBanner->isHidden()) {
		_errorBanner->hide();
		updateLayout();
	}

	const auto type = obj[u"type"_q].toString();
	const auto content = obj[u"content"_q].toString();

	if constexpr (kDebugMode) {
		if (type != u"thought"_q && type != u"text"_q && type != u"action_stream"_q) {
			LOG(("Mimicry DEV: NDJSON type=%1 content_len=%2").arg(type).arg(content.size()));
		}
	}

	// The context meter is a passive numeric update that arrives right after
	// `routing`. It must NOT fall through to the indicator-management below —
	// the generic removeRoutingIndicator() would kill the "planning next
	// moves" bubble the instant it appears, collapsing the turn frame. Handle
	// it here and return without touching the live log.
	if (type == u"context_usage"_q) {
		_ctxReal = true;
		_ctxUsed = qint64(obj[u"used"_q].toDouble());
		_ctxLimit = qint64(obj[u"limit"_q].toDouble());
		_ctxBreakdown = obj[u"breakdown"_q].toArray();
		if (!obj[u"estimated"_q].toBool()) {
			// Learn the real System-prompt and Perception weights from the
			// server-counted breakdown, stored SEPARATELY so the pre-job
			// estimate can show the same two labels the real breakdown does
			// (no "Base prompt" vs "System prompt"/"Perception" mismatch
			// across chats). The client never holds prompts — only these
			// numbers.
			auto sys = 0., percept = 0.;
			for (const auto v : _ctxBreakdown) {
				const auto row = v.toObject();
				const auto label = row[u"label"_q].toString();
				if (label == u"System prompt"_q) {
					sys = row[u"tokens"_q].toDouble();
				} else if (label == u"Perception"_q) {
					percept = row[u"tokens"_q].toDouble();
				}
			}
			if (sys > 0) {
				auto all = LoadModelPrefs();
				all[u"_baseline_system"_q] = sys;
				all[u"_baseline_perception"_q] = percept;
				StoreModelPrefs(all);
			}
		}
		updateContextMeter(_ctxUsed, _ctxLimit);
		if (_contextRing) {
			_contextRing->update();
		}
		if (_usagePanel) {
			showUsagePanel();
		}
		return;
	}

	if (type != u"routing"_q) {
		removeRoutingIndicator();
	}

	// Drain a deferred thought close, if any. `thought_done` arms
	// `_pendingThoughtClose` instead of finalizing immediately so that
	// (a) two `thought` events in a row inside the same exploration
	// merge into a single bubble (no transient close/reopen flicker)
	// and (b) any other event (grep widget, exploration_end, text,
	// drafting, action, done) finalizes the bubble in place exactly
	// once before doing its own work.
	//
	// The inside-exploration finalize path returns the global
	// `_logHeight` unchanged (the wrapper itself owns the layout via
	// `layoutExplorationContents`), so we must not write `+kMsgSpacing`
	// onto it from the caller — that would push `_logHeight` past the
	// wrapper for no reason and create a phantom gap that the next
	// indicator (routing/drafting) would draw into.
	if (_pendingThoughtClose
		&& _streamingThoughtBubble
		&& type != u"thought"_q) {
		const bool wasInExploration = _explorationActive
			&& _explorationInner
			&& _streamingThoughtBubble->parentWidget()
				== _explorationInner.data();
		const int ret = finalizeStreamingThought();
		if (!wasInExploration) {
			_logHeight = ret + kMsgSpacing;
		}
		_pendingThoughtClose = false;
	} else if (_pendingThoughtClose && !_streamingThoughtBubble) {
		_pendingThoughtClose = false;
	}

	// Refresh the placement anchor before any handler runs so every
	// new bubble (routing indicator, drafting indicator, exploration
	// wrapper, action card, etc.) is positioned below whatever is
	// currently visible. Without this, handlers that don't have a
	// matching `remove*` indicator to recompute via `_logHeight` rely
	// on a value that may be stale — e.g. after `exploration_end` the
	// wrapper's bottom is in `_logHeight`, but a later `appendToLog`
	// or pool reshuffle can rewind it back to `_totalLogHeight`,
	// silently sliding the next widget on top of the wrapper.
	_logHeight = currentVisibleLogBottom();

	if (type == u"routing"_q) {
		// Reuse the thinking-dots Y so the swap from "thinking..." to
		// "planning next moves..." doesn't introduce a visible jump.
		// Without this, removeThinkingBubble + currentVisibleLogBottom
		// resets _logHeight to _totalLogHeight (which already bakes a
		// trailing spacing in), and the new indicator ends up shifted
		// further down by another kMsgSpacing.
		const int slotY = _thinkingBubble
			? _thinkingBubble->y()
			: (_logHeight + kMsgSpacing);
		removeThinkingBubble();
		// Routing is a transient between-iteration indicator — per the
		// grouping formula it does NOT break a run, so any open exploration
		// wrapper stays alive and keeps absorbing the next iteration's
		// thoughts/greps. The routing bubble draws below it and is cleared
		// by the next entry's removeThinkingBubble before that entry nests.
		flushStreamingResponseToPool();
		if (!_routingBubble) {
			const int savedScrollY = _scroll->scrollTop();
			_routingBubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
			_routingLabel = Ui::CreateChild<Ui::FlatLabel>(
				_routingBubble, u"planning next moves."_q, st::mimicryLogSystem);
			_routingLabel->setSelectable(true);
			_routingLabel->installEventFilter(this);
			_routingLabel->resizeToWidth(availableTextWidth());
			_routingLabel->moveToLeft(0, 0);
			_routingLabel->show();
			_routingBubble->resize(availableTextWidth(), _routingLabel->height());
			_routingBubble->moveToLeft(contentLeftOffset(), slotY);
			_routingBubble->show();
			_logHeight = _routingBubble->y() + _routingBubble->height();
			_routingDots = 1;
			_routingTimer.setCallback([this] {
				if (!_routingLabel) return;
				_routingDots = (_routingDots % 3) + 1;
				_routingLabel->setText(u"planning next moves"_q + QString(_routingDots, u'.'));
			});
			_routingTimer.callEach(400);
			relayoutLog();
			recountSpacer();
			_scroll->scrollToY(savedScrollY);
			crl::on_main(this, [=] { _scroll->scrollToY(savedScrollY); });
		}
	} else if (type == u"exploration_start"_q) {
		// Same Y-reuse trick as routing: the wrapper takes the thinking
		// dots' slot so its top edge sits where the user expects (right
		// below the previous bubble + spacing) instead of drifting down.
		const int slotY = _thinkingBubble
			? _thinkingBubble->y()
			: (_logHeight + kMsgSpacing);
		removeThinkingBubble();
		const auto labelRunning = obj[u"label"_q].toString();
		const auto toolKind = obj[u"tool"_q].toString();
		// Past-tense form is derived locally so the C++ owns the final
		// wording. Server only sends the running label.
		QString labelDone = u"Explored"_q;
		if (labelRunning.startsWith(u"Reviewing"_q, Qt::CaseInsensitive)) {
			labelDone = u"Reviewed"_q;
		} else if (labelRunning.startsWith(u"Exploring"_q, Qt::CaseInsensitive)) {
			labelDone = u"Explored"_q;
		}
		// Run-spanning: if a wrapper is already open (planner greps started
		// this run, or a prior think did), keep it — this think's thoughts and
		// greps nest into the existing wrapper instead of opening a second one.
		if (!(_explorationActive && _explorationInner)) {
			startExploration(labelRunning, labelDone, toolKind, slotY);
		}
	} else if (type == u"exploration_end"_q) {
		// One think/review call finished. Finalize its streaming thought so
		// the next entry starts a fresh inner bubble — but DON'T close the
		// wrapper: run-spanning means only a real break (communicate /
		// propose / done / user) ends the run. The wrapper keeps absorbing
		// the next iteration's thoughts and greps.
		if (_streamingThoughtBubble) {
			finalizeStreamingThought();
		}
	} else if (type == u"thought"_q) {
		// A `thought` event right after a `thought_done` cancels the
		// deferred close: we're staying in the same logical thought
		// block (next streaming round), so we keep appending into the
		// existing bubble. Only when no bubble is alive yet do we open
		// a new one — that's the case for the first round of a tool
		// call, or the round that follows a real grep widget.
		_pendingThoughtClose = false;
		removeThinkingBubble();
		_streamingThoughtText += content;
		if (_streamingThoughtText.trimmed().length() > 2) {
			if (!_streamingThoughtBubble) {
				createStreamingBubble(true);
			}
			if (_streamingThoughtLabel) {
				_streamingThoughtLabel->setText(_streamingThoughtText);
				layoutStreamingThoughtBubble();
				bumpYForBubble(
					_streamingThoughtBubble->y()
						+ _streamingThoughtBubble->height());
				// The body's geometry grows correctly every token but the
				// paint goes stale inside the exploration
				// column because setText's invalidation fires before the inner
				// column is resized below it. A synchronous repaint paints the
				// label's full current rect right now — surfacing the streamed
				// text smoothly, with none of the blink/jerk of a hide()/show()
				// toggle (which also corrupted the finalize height delta and
				// caused the collapsed-thought overlap). One label, so it stays
				// premium-smooth as tokens arrive. For a 2nd thought deep in the
				// inner stack (after the 1st collapsed + greps stacked), a lone
				// label repaint paints within a stale ancestor clip and sticks on
				// the first tokens until a collapse/expand. Repaint the whole
				// exploration wrapper subtree instead — the same full paint expand
				// would do, at the freshly-resized geometry, minus the blink.
				if (_explorationActive && _explorationBubble) {
					_explorationBubble->repaint();
				} else {
					_streamingThoughtLabel->repaint();
				}
			}
			relayoutLog();
		}
	} else if (type == u"thought_done"_q) {
		// Defer the close. The dispatcher's drain step at the top of
		// `processForegroundEvent` finalizes the bubble when (and
		// only when) a non-`thought` event arrives. Until then a
		// follow-up `thought` event keeps appending into the same
		// bubble, so consecutive rounds inside one exploration are
		// rendered as a single visual block.
		_pendingThoughtClose = true;
		_expectNewThoughtBlock = false;
		flushStreamingResponseToPool();
	} else if (type == u"text"_q) {
		removeThinkingBubble();
		// Assistant text starts streaming — exploration (if any) is over.
		closeActiveExplorationOnError();
		if (_streamingThoughtBubble) {
			_logHeight = finalizeStreamingThought() + kMsgSpacing;
		}
		_expectNewThoughtBlock = false;
		if (!_streamingResponseBubble) createStreamingBubble(false);
		_streamingResponseText += content;
		if (_streamingResponseLabel) {
			_streamingResponseLabel->setText(_streamingResponseText);
			const auto w = availableTextWidth();
			_streamingResponseLabel->resizeToWidth(w);
			_streamingResponseBubble->resize(w, _streamingResponseLabel->height());
		}
		if (_streamingResponseBubble) {
			_logHeight = _streamingResponseBubble->y() + _streamingResponseBubble->height();
			relayoutLog();
		}
	} else if (type == u"grep"_q) {
		removeThinkingBubble();
		// Greps are identical regardless of source (planner/think/reviewer).
		// Client-owned run grouping (n+m>1): if no wrapper is open yet, a grep
		// that follows a held first grep OR a live thought is the 2nd entry of
		// a run, so open the wrapper now — startExploration migrates a live
		// thought and absorbs a held first grep. A grep with nothing pending is
		// the run's 1st: held live below (not pooled, not logged) until a 2nd
		// entry confirms the run, or a break ends it lone.
		if (!(_explorationActive && _explorationInner)
			&& (_pendingGrepBubble || _streamingThoughtBubble)) {
			startExploration(u"Exploring"_q, u"Explored"_q, QString(), -1);
		}
		const bool insideExploration = _explorationActive && _explorationInner;
		const bool deferLoneGrep = !insideExploration;

		// Inside the wrapper, freeze the live thought so the grep appears below
		// it. When deferring there is no live thought to finalize.
		if (_streamingThoughtBubble && !insideExploration) {
			_logHeight = finalizeStreamingThought() + kMsgSpacing;
		} else if (_streamingThoughtBubble && insideExploration) {
			finalizeStreamingThought();
		}
		flushStreamingResponseToPool();
		_expectNewThoughtBlock = false;

		const auto query = obj[u"query"_q].toString();
		// Resolve numeric chat_id targets to a friendly chat name so
		// the user sees "in @username" / "in DisplayName" instead of
		// the raw bare ID. Non-numeric targets (e.g. grep_contact's
		// "contacts") and unloaded peers fall through unchanged.
		const auto target = resolveGrepTargetForDisplay(
			obj[u"target"_q].toString());
		const auto grepText = u"grepping '%1' in %2..."_q.arg(query, target);

		// A deferred (lone-so-far) grep is committed to the log only when it
		// resolves — absorbed into a wrapper, or pooled standalone — so the
		// persisted order stays correct without any reordering.
		if (!deferLoneGrep) {
			_displayLog.append({ u"grep"_q, grepText });
			_contextLog.append({ u"grep"_q, grepText });
		}

		const int savedScrollY = _scroll->scrollTop();

		QWidget *parent = insideExploration
			? static_cast<QWidget*>(_explorationInner.data())
			: static_cast<QWidget*>(_logInner);
		auto grepBubble = Ui::CreateChild<Ui::RpWidget>(parent);
		grepBubble->installEventFilter(this);
		auto grepLabel = Ui::CreateChild<Ui::FlatLabel>(grepBubble, grepText, st::mimicryLogSystem);
		grepLabel->setSelectable(true);
		grepLabel->installEventFilter(this);
		const auto bw = textWidthForParent(parent);
		grepLabel->resizeToWidth(bw);
		grepLabel->moveToLeft(0, 0);
		grepLabel->show();
		grepBubble->resize(bw, grepLabel->height());
		// Same no-trailing semantic as nextYForBubble: leading
		// separator only when the inner stack already has content.
		const int grepY = insideExploration
			? ((_explorationInnerHeight > 0)
				? (_explorationInnerHeight + kExplorationInnerSpacing)
				: 0)
			: (_logHeight + kMsgSpacing);
		grepBubble->moveToLeft(contentXForBubble(parent), grepY);
		grepBubble->show();
		const int newBottom = grepBubble->y() + grepBubble->height();
		if (insideExploration) {
			_explorationInnerHeight = qMax(_explorationInnerHeight, newBottom);
			layoutExplorationContents();
			++_explorationGreps;
		} else {
			_logHeight = newBottom;
		}
		if (deferLoneGrep) {
			// Hold this grep as the run's first entry. grep_done will set its
			// final text but won't pool it; the next thought/grep absorbs it
			// into a wrapper, or the next break commits it standalone.
			_pendingGrepBubble = grepBubble;
			_pendingGrepText.clear();
		}

		ActiveGrep entry;
		entry.label = grepLabel;
		entry.query = query;
		entry.target = target;
		_activeGreps.push_back(std::move(entry));

		_grepDots = 3;
		_grepDotsTimer.setCallback([this] {
			if (_activeGreps.empty()) return;
			_grepDots = (_grepDots % 3) + 1;
			const auto dots = QString(u"."_q).repeated(_grepDots);
			for (const auto &g : _activeGreps) {
				if (!g.label) continue;
				g.label->setText(
					u"grepping '%1' in %2"_q.arg(g.query, g.target) + dots);
			}
		});
		_grepDotsTimer.callEach(500);

		if (obj.contains(u"chat_ids"_q) && _historyWidget) {
			const auto session = &_historyWidget->controller()->session();
			QVector<qint64> ids;
			for (const auto &v : obj[u"chat_ids"_q].toArray()) {
				ids.append(static_cast<qint64>(v.toDouble(0)));
			}
			if (!ids.isEmpty()) {
				Mimicry::Sync::StartGrepSyncForChats(not_null(session), ids);
			}
		}

		relayoutLog();
		recountSpacer();
		_scroll->scrollToY(savedScrollY);
		crl::on_main(this, [=] { _scroll->scrollToY(savedScrollY); });
	} else if (type == u"grep_done"_q && !_activeGreps.empty()) {
		// `grep_done` is FIFO-matched to the corresponding `grep`
		// event (server emits them in `parsed_calls` order after
		// gather; payload itself doesn't identify which grep). So we
		// pop the front of `_activeGreps` and treat THAT as the one
		// that just finished. Multiple parallel greps each get their
		// own pop on subsequent `grep_done` events. The dots timer
		// keeps running until every grep finishes.
		auto entry = std::move(_activeGreps.front());
		_activeGreps.erase(_activeGreps.begin());
		if (_activeGreps.empty()) {
			_grepDotsTimer.cancel();
		}

		const auto found = obj[u"found"_q].toBool(true);
		const auto finalText = found
			? u"grepped '%1' in %2."_q.arg(entry.query, entry.target)
			: u"failed grepping '%1' in %2."_q.arg(entry.query, entry.target);

		// Match the displayLog/contextLog entry by walking FORWARD
		// to the first still-running "grepping ..." entry. Walking
		// backward to the last "grep" entry (the old behaviour) was
		// only correct when greps ran one-at-a-time; with parallel
		// greps multiple "grepping ..." entries coexist and FIFO
		// ordering on the wire pairs the oldest one with this
		// `grep_done`.
		const auto runningPrefix = u"grepping "_q;
		for (int i = 0; i < _displayLog.size(); ++i) {
			if (_displayLog[i].first == u"grep"_q
				&& _displayLog[i].second.startsWith(runningPrefix)) {
				_displayLog[i].second = finalText;
				break;
			}
		}
		for (int i = 0; i < _contextLog.size(); ++i) {
			if (_contextLog[i].first == u"grep"_q
				&& _contextLog[i].second.startsWith(runningPrefix)) {
				_contextLog[i].second = finalText;
				break;
			}
		}

		// Routing here mirrors how the grep widget was parented:
		// if it lives under _explorationInner it stays in place
		// and just gets its label rewritten to past-tense; if it's
		// a standalone widget (planner-side or post-exploration)
		// it gets migrated into the pool. The migrate path uses
		// the live bubble's *actual* Y as the new cumulative entry
		// — the older formula (`_cumulativeY.last() + lastH +
		// spacing`) had no awareness of any other live widgets
		// (a previous live grep, the routing indicator, etc.) that
		// were sitting between the last pool entry and where the
		// live grep actually rendered. That mismatch is what made
		// freshly migrated grep entries overlap the next live
		// widget. Using parentWidget() rather than
		// _explorationActive keeps grep_done robust against state
		// changes between the two events (e.g. the exploration
		// ending right between grep and grep_done).
		Ui::FlatLabel *grepLabel = entry.label.data();
		QWidget *grepBubble = grepLabel ? grepLabel->parentWidget() : nullptr;
		const bool grepInsideExploration = grepBubble
			&& _explorationInner
			&& grepBubble->parentWidget() == _explorationInner.data();

		if (grepInsideExploration) {
			if (grepLabel) {
				grepLabel->setText(finalText);
				grepBubble->resize(
					grepBubble->width(),
					grepLabel->height());
			}
			layoutExplorationContents();
			saveCurrentChat();
		} else if (grepBubble && grepBubble == _pendingGrepBubble.data()) {
			// The run's held first grep: finalise its live label but DON'T
			// pool it — it stays live until the run resolves (absorbed into a
			// wrapper by the next thought/grep, or pooled standalone on the
			// next break).
			if (grepLabel) {
				grepLabel->setText(finalText);
				grepBubble->resize(grepBubble->width(), grepLabel->height());
			}
			_pendingGrepText = finalText;
			relayoutLog();
			recountSpacer();
		} else {
			const int liveY = grepBubble ? grepBubble->y() : 0;
			if (grepBubble) {
				grepBubble->hide();
				grepBubble->deleteLater();
			}

			const auto w = availableTextWidth();
			const int spacing = qMax(4, int(width() * 0.022));
			const auto h = measureEntryHeight(u"grep"_q, finalText, w);
			LogEntry le;
			le.role = u"grep"_q;
			le.text = finalText;
			le.cachedHeight = h;
			_logEntries.append(le);
			_cumulativeY.append(liveY);
			_totalLogHeight = qMax(
				_totalLogHeight,
				liveY + h + spacing);
			_logHeight = _totalLogHeight;
			updatePool();

			saveCurrentChat();
		}
	} else if (type == u"action_stream"_q) {
		removeThinkingBubble();
		_actionStreamBuffer += obj[u"chunk"_q].toString();
	} else if (type == u"drafting"_q) {
		// Y-reuse: if the thinking dots were the last live indicator
		// (no streaming thought / response in flight), the drafting
		// indicator should appear in the same slot. Otherwise we fall
		// back to the regular `_logHeight + kMsgSpacing` placement
		// since finalize / flush above already updated _logHeight to
		// the bottom of whatever they just promoted.
		const bool noStreaming = !_streamingThoughtBubble
			&& !_streamingResponseBubble;
		const int slotY = (_thinkingBubble && noStreaming)
			? _thinkingBubble->y()
			: -1;
		removeThinkingBubble();
		removeDraftingIndicator();
		closeActiveExplorationOnError();
		if (_streamingThoughtBubble) {
			_logHeight = finalizeStreamingThought() + kMsgSpacing;
		}
		if (flushStreamingResponseToPool()) {
			saveCurrentChat();
		}
		const int savedScrollY = _scroll->scrollTop();
		_draftingBubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
		_draftingLabel = Ui::CreateChild<Ui::FlatLabel>(
			_draftingBubble, u"drafting the message."_q, st::mimicryLogSystem);
		_draftingLabel->setAttribute(Qt::WA_TransparentForMouseEvents, true);
		const auto bw = availableTextWidth();
		_draftingLabel->resizeToWidth(bw);
		_draftingLabel->moveToLeft(0, 0);
		_draftingLabel->show();
		_draftingBubble->resize(bw, _draftingLabel->height());
		_draftingBubble->moveToLeft(
			contentLeftOffset(),
			(slotY >= 0) ? slotY : (_logHeight + kMsgSpacing));
		_draftingBubble->show();
		_logHeight = _draftingBubble->y() + _draftingBubble->height();
		_draftingDots = 1;
		_draftingTimer.setCallback([this] {
			if (!_draftingLabel) return;
			_draftingDots = (_draftingDots % 3) + 1;
			const auto dots = QString(u"."_q).repeated(_draftingDots);
			_draftingLabel->setText(u"drafting the message"_q + dots);
		});
		_draftingTimer.callEach(500);
		relayoutLog();
		recountSpacer();
		_scroll->scrollToY(savedScrollY);
		crl::on_main(this, [=] { _scroll->scrollToY(savedScrollY); });
	} else if (type == u"drafting_done"_q) {
		removeDraftingIndicator();
	} else if (type == u"action"_q) {
		removeThinkingBubble();
		removeDraftingIndicator();
		if (_streamingThoughtBubble) {
			_logHeight = finalizeStreamingThought() + kMsgSpacing;
		}
		if (flushStreamingResponseToPool()) {
			saveCurrentChat();
		}
		const auto targetName = obj[u"target_chat_name"_q].toString();
		const auto targetChatId = static_cast<uint64>(obj[u"target_chat_id"_q].toDouble(0));

		QVector<ActionMessage> actionMessages;
		if (obj.contains(u"messages"_q)) {
			for (const auto &v : obj[u"messages"_q].toArray()) {
				const auto m = v.toObject();
				actionMessages.append({
					m[u"text"_q].toString(),
					m[u"delay_ms"_q].toInt(0),
				});
			}
		}
		QString previewText;
		if (!actionMessages.isEmpty()) {
			QStringList parts;
			for (const auto &m : actionMessages) {
				parts.append(m.text);
			}
			previewText = parts.join(u"\n---\n"_q);
		} else {
			previewText = obj[u"message"_q].toString();
			actionMessages.append({previewText, 0});
		}

		_actionShownThisTurn = true;
		_actionStreamBuffer.clear();
		createActionEntry(u"send_message"_q, targetChatId, targetName, previewText, actionMessages);
	} else if (type == u"need_history"_q) {
		const auto chatId = static_cast<qint64>(obj[u"chat_id"_q].toDouble(0));
		const auto n = obj[u"n"_q].toInt(30);
		const auto rid = obj[u"rid"_q].toString();
		const auto date = obj[u"date"_q].toString();
		if (_historyWidget && chatId > 0) {
			const auto session = &_historyWidget->controller()->session();
			Mimicry::Context::FetchAndProvideHistory(
				not_null(session), chatId, n, date, rid);
		}
	} else if (type == u"job_log"_q) {
		const auto entry = obj[u"entry"_q].toObject();
		if (!entry.isEmpty()) {
			_contextLog.append({ u"job_log"_q, QString::fromUtf8(QJsonDocument(entry).toJson(QJsonDocument::Compact)) });
		}
	} else if (type == u"auto_accept"_q) {
		if (findActionPendingIndex() >= 0 && _historyWidget) {
			const auto pa = ChatStorage::LoadPendingAction(_currentChatId);
			if (pa.has_value()) {
				_chatJobStatuses[_currentChatId] = ChatJobStatus::None;
				updateBadge();
				updateActionLogEntry(u"action_sent"_q);
				{
					const auto ctxEntry = u"[message sent to \"%1\" (chat_id=%2)]\n%3"_q
						.arg(pa->resolvedDisplayName.isEmpty() ? pa->targetChatName : pa->resolvedDisplayName)
						.arg(pa->targetChatId)
						.arg(pa->messageText);
					_contextLog.append({ u"action_sent"_q, ctxEntry });
				}
				ChatStorage::ClearPendingAction(_currentChatId);
				saveCurrentChat();

				const auto action = *pa;
				if (action.actionType == u"send_message"_q) {
					auto chatId = static_cast<uint64>(action.targetChatId);
					auto chatName = action.targetChatName;
					const auto session = &_historyWidget->controller()->session();
					if (chatId == 0 && !chatName.isEmpty()) {
						const auto nameLower = chatName.toLower();
						for (const auto &row : session->data().chatsList()->indexed()->all()) {
							const auto h = row->key().history();
							if (!h) continue;
							const auto p = h->peer.get();
							if (p->name().toLower().contains(nameLower)) {
								chatId = p->id.value;
								chatName = p->name();
								break;
							}
						}
					}
					if (chatId == 0) {
						chatId = currentChatId();
						if (chatName.isEmpty()) chatName = currentChatName();
					}
					Mimicry::Context::SendMessageToChat(
						not_null(session), chatId, chatName, action.messageText,
						[](bool, const QString &) {});
				}
			}
		}
	} else if (type == u"auto_decline"_q) {
		if (findActionPendingIndex() >= 0) {
			const auto decPa = ChatStorage::LoadPendingAction(_currentChatId);
			_chatJobStatuses[_currentChatId] = ChatJobStatus::None;
			updateBadge();
			updateActionLogEntry(u"action_declined"_q);
			if (decPa.has_value()) {
				const auto ctxEntry = u"[auto-declined message to \"%1\" (chat_id=%2)]\n%3"_q
					.arg(decPa->resolvedDisplayName.isEmpty() ? decPa->targetChatName : decPa->resolvedDisplayName)
					.arg(decPa->targetChatId)
					.arg(decPa->messageText);
				_contextLog.append({ u"action_declined"_q, ctxEntry });
			} else {
				_contextLog.append({ u"action_declined"_q, u"[auto-declined]"_q });
			}
			ChatStorage::ClearPendingAction(_currentChatId);
			saveCurrentChat();
		}
	} else if (type == u"done"_q) {
		const int savedScrollY = _scroll->scrollTop();
		closeActiveExplorationOnError();
		if (_streamingThoughtBubble) {
			_logHeight = finalizeStreamingThought() + kMsgSpacing;
		}
		if (flushStreamingResponseToPool()) {
			_scrollToBottomScheduled = false;
		}
		relayoutLog();
		if (!_actionShownThisTurn && _onStreamResponse) {
			_onStreamResponse(_streamingResponseText);
		}
		const auto hadActionThisTurn = _actionShownThisTurn;
		_actionShownThisTurn = false;
		// Settle the ring: if the turn reported real usage, _ctxReal is true
		// and this only re-derives the limit; if it errored before any
		// context_usage, this recomputes the estimate over everything that
		// landed (the user message + any error text).
		refreshContextEstimate();
		saveCurrentChat();
		_scroll->scrollToY(savedScrollY);
		crl::on_main(this, [=] { _scroll->scrollToY(savedScrollY); });
		if (actionAutoMode() && findActionPendingIndex() >= 0) {
			if (hadActionThisTurn) {
				_loading = true;
				toggleStopMode(true);
				appendThinkingBubble();
				sendChatRequestStream(u"ACTION_AUTO_VERIFY"_q,
					[=](const QString &) {},
					[=](const QString &) {},
					[=] {});
			} else {
				const auto orphanPa = ChatStorage::LoadPendingAction(_currentChatId);
				_chatJobStatuses[_currentChatId] = ChatJobStatus::None;
				updateBadge();
				updateActionLogEntry(u"action_declined"_q);
				if (orphanPa.has_value()) {
					const auto ctxEntry = u"[auto-declined message to \"%1\" (chat_id=%2)]\n%3"_q
						.arg(orphanPa->resolvedDisplayName.isEmpty() ? orphanPa->targetChatName : orphanPa->resolvedDisplayName)
						.arg(orphanPa->targetChatId)
						.arg(orphanPa->messageText);
					_contextLog.append({ u"action_declined"_q, ctxEntry });
				} else {
					_contextLog.append({ u"action_declined"_q, u"[auto-declined]"_q });
				}
				ChatStorage::ClearPendingAction(_currentChatId);
				saveCurrentChat();
			}
		}
	}

	int viewportH = _scroll->height();
	int currentScroll = _scroll->scrollTop();
	int contentBottom = _logHeight;

	if (_streamingResponseBubble) {
		contentBottom = _streamingResponseBubble->y() + _streamingResponseBubble->height();
	} else if (_streamingThoughtBubble) {
		contentBottom = _streamingThoughtBubble->y() + _streamingThoughtBubble->height();
	}

	_logInner->resize(_logInner->width(), qMax(_logInner->height(), contentBottom + viewportH));

	if (_userWasAtBottom && contentBottom > currentScroll + viewportH - kPadding) {
		_scroll->scrollToY(contentBottom - viewportH + kPadding * 2);
	}

	recountSpacer();
	updateCardsPhysics();
}

void Sidebar::saveBackgroundJob(const std::shared_ptr<BackgroundJob> &job) {
	ChatData data;
	data.id = job->sidebarChatId;
	data.name = job->chatDisplayName;
	data.log = job->displayLog;
	data.contextLog = job->contextLog;
	data.lastJobStartIdx = job->lastJobStartIdx;
	if (job->pendingAction.has_value()) {
		PendingActionData pad;
		pad.actionType = job->pendingAction->actionType;
		pad.targetChatId = job->pendingAction->targetChatId;
		pad.targetChatName = job->pendingAction->targetChatName;
		pad.messageText = job->pendingAction->messageText;
		pad.resolvedDisplayName = job->pendingAction->resolvedDisplayName;
		data.pendingAction = pad;
	}
	data.queuedMessages = ChatStorage::LoadQueuedMessages(job->sidebarChatId);
	ChatStorage::SaveChat(data);
}

void Sidebar::processBackgroundEvent(const QString &jobId, const QJsonObject &obj) {
	auto it = _backgroundJobs.find(jobId);
	if (it == _backgroundJobs.end()) return;
	auto &job = *it;

	const auto type = obj[u"type"_q].toString();
	const auto content = obj[u"content"_q].toString();

	if (type == u"need_history"_q) {
		const auto chatId = static_cast<qint64>(obj[u"chat_id"_q].toDouble(0));
		const auto n = obj[u"n"_q].toInt(30);
		const auto rid = obj[u"rid"_q].toString();
		const auto date = obj[u"date"_q].toString();
		if (_historyWidget && chatId > 0) {
			const auto session = &_historyWidget->controller()->session();
			Mimicry::Context::FetchAndProvideHistory(
				not_null(session), chatId, n, date, rid);
		}
	} else if (type == u"exploration_start"_q) {
		// Background equivalent of the foreground startExploration —
		// just records the marker into the displayLog so when the
		// user switches back, reattachFromBackground's replay path
		// rebuilds the wrapper correctly.
		const auto labelRunning = obj[u"label"_q].toString();
		const auto toolKind = obj[u"tool"_q].toString();
		QString labelDone = u"Explored"_q;
		if (labelRunning.startsWith(u"Reviewing"_q, Qt::CaseInsensitive)) {
			labelDone = u"Reviewed"_q;
		}
		const auto markerText = (labelRunning.isEmpty() ? u"Exploring..."_q : labelRunning)
			+ u"|"_q
			+ labelDone
			+ u"|"_q
			+ toolKind;
		job->displayLog.append({ u"exploration_start"_q, markerText });
		saveBackgroundJob(job);
	} else if (type == u"exploration_end"_q) {
		const auto summary = obj[u"summary"_q].toObject();
		const auto durationMs = summary.value(u"duration_ms"_q).toInt(0);
		const auto secStr = QString::number(durationMs / 1000.0, 'f', 1);
		job->displayLog.append({ u"exploration_end"_q, secStr });
		saveBackgroundJob(job);
	} else if (type == u"thought"_q) {
		if (job->streamingThought.isEmpty()) {
			job->thoughtStartMs = QDateTime::currentMSecsSinceEpoch();
		}
		job->streamingThought += content;
	} else if (type == u"thought_done"_q) {
		if (!job->streamingThought.isEmpty()) {
			const auto elapsed = (QDateTime::currentMSecsSinceEpoch() - job->thoughtStartMs) / 1000.0;
			const auto secStr = QString::number(elapsed, 'f', 1);
			const auto entry = secStr + u"|"_q + job->streamingThought;
			job->displayLog.append({u"thought"_q, entry});
			job->contextLog.append({u"thought"_q, entry});
			job->streamingThought.clear();
			job->thoughtStartMs = 0;
		}
		if (!job->streamingResponse.isEmpty()) {
			job->displayLog.append({u"assistant"_q, job->streamingResponse});
			job->contextLog.append({u"assistant"_q, job->streamingResponse});
			job->streamingResponse.clear();
		}
		saveBackgroundJob(job);
	} else if (type == u"text"_q) {
		job->streamingResponse += content;
	} else if (type == u"grep"_q) {
		if (!job->streamingResponse.isEmpty()) {
			job->displayLog.append({u"assistant"_q, job->streamingResponse});
			job->contextLog.append({u"assistant"_q, job->streamingResponse});
			job->streamingResponse.clear();
		}
		const auto query = obj[u"query"_q].toString();
		// Same resolution as the foreground handler so background
		// jobs persist friendly chat names rather than bare IDs.
		const auto target = resolveGrepTargetForDisplay(
			obj[u"target"_q].toString());
		job->activeGreps.append({ query, target });
		const auto grepText = u"grepping '%1' in %2..."_q.arg(query, target);
		job->displayLog.append({u"grep"_q, grepText});
		job->contextLog.append({u"grep"_q, grepText});
	} else if (type == u"grep_done"_q && !job->activeGreps.isEmpty()) {
		// Mirrors the foreground FIFO matching: pop the oldest (front)
		// entry and rewrite the FIRST still-running "grepping ..."
		// line in the logs. The wire ordering between server `grep`
		// and `grep_done` events is FIFO so this is correct even with
		// parallel calls.
		const auto qt = job->activeGreps.takeFirst();
		const auto found = obj[u"found"_q].toBool(true);
		const auto finalText = found
			? u"grepped '%1' in %2."_q.arg(qt.first, qt.second)
			: u"failed grepping '%1' in %2."_q.arg(qt.first, qt.second);
		const auto runningPrefix = u"grepping "_q;
		for (int i = 0; i < job->displayLog.size(); ++i) {
			if (job->displayLog[i].first == u"grep"_q
				&& job->displayLog[i].second.startsWith(runningPrefix)) {
				job->displayLog[i].second = finalText;
				break;
			}
		}
		for (int i = 0; i < job->contextLog.size(); ++i) {
			if (job->contextLog[i].first == u"grep"_q
				&& job->contextLog[i].second.startsWith(runningPrefix)) {
				job->contextLog[i].second = finalText;
				break;
			}
		}
		saveBackgroundJob(job);
	} else if (type == u"action"_q) {
		if (!job->streamingResponse.isEmpty()) {
			job->displayLog.append({u"assistant"_q, job->streamingResponse});
			job->contextLog.append({u"assistant"_q, job->streamingResponse});
			job->streamingResponse.clear();
		}
		const auto targetName = obj[u"target_chat_name"_q].toString();
		const auto targetChatId = static_cast<uint64>(obj[u"target_chat_id"_q].toDouble(0));
		QVector<ActionMessage> actionMessages;
		if (obj.contains(u"messages"_q)) {
			for (const auto &v : obj[u"messages"_q].toArray()) {
				const auto m = v.toObject();
				actionMessages.append({m[u"text"_q].toString(), m[u"delay_ms"_q].toInt(0)});
			}
		}
		if (actionMessages.isEmpty()) {
			actionMessages.append({obj[u"message"_q].toString(), 0});
		}
		PendingAction pa;
		pa.actionType = u"send_message"_q;
		pa.targetChatId = targetChatId;
		pa.targetChatName = targetName;
		QStringList parts;
		for (const auto &m : actionMessages) parts.append(m.text);
		pa.messageText = parts.join(u"\n---\n"_q);
		pa.messages = actionMessages;
		const auto logText = targetName + u"\t"_q + pa.messageText;
		job->displayLog.append({u"action_pending"_q, logText});
		const auto contextEntry = u"[proposed message to \"%1\" (chat_id=%2)]\n%3"_q
			.arg(targetName)
			.arg(targetChatId)
			.arg(pa.messageText);
		job->contextLog.append({u"action_pending"_q, contextEntry});
		job->pendingAction = std::move(pa);
		job->actionShown = true;
		_chatJobStatuses[jobId] = ChatJobStatus::Hitl;
		updateBadge();
		saveBackgroundJob(job);
	} else if (type == u"auto_accept"_q) {
		if (job->pendingAction.has_value() && _historyWidget) {
			const auto &pa = *job->pendingAction;
			if (pa.actionType == u"send_message"_q) {
				auto chatId = static_cast<uint64>(pa.targetChatId);
				auto chatName = pa.targetChatName;
				const auto session = &_historyWidget->controller()->session();
				if (chatId == 0) {
					chatId = currentChatId();
					if (chatName.isEmpty()) chatName = currentChatName();
				}
				Mimicry::Context::SendMessageToChat(
					not_null(session), chatId, chatName, pa.messageText,
					[](bool, const QString &) {});
			}
			job->displayLog.append({ u"action_sent"_q, job->pendingAction->messageText });
			{
				const auto &bpa = *job->pendingAction;
				const auto ctxEntry = u"[message sent to \"%1\" (chat_id=%2)]\n%3"_q
					.arg(bpa.targetChatName).arg(bpa.targetChatId).arg(bpa.messageText);
				job->contextLog.append({ u"action_sent"_q, ctxEntry });
			}
			job->pendingAction.reset();
			saveBackgroundJob(job);
		}
	} else if (type == u"auto_decline"_q) {
		if (job->pendingAction.has_value()) {
			job->displayLog.append({ u"action_declined"_q, job->pendingAction->messageText });
			{
				const auto &bpa = *job->pendingAction;
				const auto ctxEntry = u"[auto-declined message to \"%1\" (chat_id=%2)]\n%3"_q
					.arg(bpa.targetChatName).arg(bpa.targetChatId).arg(bpa.messageText);
				job->contextLog.append({ u"action_declined"_q, ctxEntry });
			}
			job->pendingAction.reset();
			saveBackgroundJob(job);
		}
	} else if (type == u"job_log"_q) {
		const auto entry = obj[u"entry"_q].toObject();
		if (!entry.isEmpty()) {
			job->contextLog.append({ u"job_log"_q, QString::fromUtf8(QJsonDocument(entry).toJson(QJsonDocument::Compact)) });
		}
	} else if (type == u"done"_q) {
		if (!job->streamingThought.isEmpty()) {
			const auto elapsed = job->thoughtStartMs
				? (QDateTime::currentMSecsSinceEpoch() - job->thoughtStartMs) / 1000.0
				: 0.0;
			const auto secStr = QString::number(elapsed, 'f', 1);
			const auto entry = secStr + u"|"_q + job->streamingThought;
			job->displayLog.append({u"thought"_q, entry});
			job->contextLog.append({u"thought"_q, entry});
			job->streamingThought.clear();
			job->thoughtStartMs = 0;
		}
		if (!job->streamingResponse.isEmpty()) {
			job->displayLog.append({u"assistant"_q, job->streamingResponse});
			job->contextLog.append({u"assistant"_q, job->streamingResponse});
			job->streamingResponse.clear();
		}
		if (!job->streamRequestId.isEmpty()) {
			Mimicry::Rpc::CancelStreaming(job->streamRequestId);
			job->streamRequestId.clear();
		}
		job->finished = true;
		if (!job->pendingAction.has_value()) {
			_chatJobStatuses[jobId] = ChatJobStatus::Done;
			updateBadge();
		}
		saveBackgroundJob(job);
	}
}

void Sidebar::handleBackgroundFinished(const QString &jobId, bool hadError) {
	auto it = _backgroundJobs.find(jobId);
	if (it == _backgroundJobs.end()) return;
	auto &job = *it;
	if (job->finished) return;

	if (!job->streamingThought.isEmpty()) {
		const auto elapsed = job->thoughtStartMs
			? (QDateTime::currentMSecsSinceEpoch() - job->thoughtStartMs) / 1000.0
			: 0.0;
		const auto secStr = QString::number(elapsed, 'f', 1);
		const auto entry = secStr + u"|"_q + job->streamingThought;
		job->displayLog.append({u"thought"_q, entry});
		job->contextLog.append({u"thought"_q, entry});
		job->streamingThought.clear();
		job->thoughtStartMs = 0;
	}
	if (!job->streamingResponse.isEmpty()) {
		job->displayLog.append({u"assistant"_q, job->streamingResponse});
		job->contextLog.append({u"assistant"_q, job->streamingResponse});
		job->streamingResponse.clear();
	}
	job->streamRequestId.clear();
	job->finished = true;
	if (hadError) {
		_chatJobStatuses[jobId] = ChatJobStatus::Error;
		updateBadge();
	} else if (!job->pendingAction.has_value()
		&& _chatJobStatuses.value(jobId) == ChatJobStatus::None) {
		_chatJobStatuses[jobId] = ChatJobStatus::Done;
		updateBadge();
	}
	saveBackgroundJob(job);
}

void Sidebar::detachToBackground() {
	if (findActionPendingIndex() >= 0) {
		_chatJobStatuses[_currentChatId] = ChatJobStatus::Hitl;
		updateBadge();
	}

	// Special-case: foreground was a still-active mirror. The
	// underlying RPC stream is owned by the parent, not by us, so
	// the regular `_streamRequestId.isEmpty()` early-out would skip
	// detachment entirely and leak the live state. We instead
	// rebuild a mirror BackgroundJob so the dispatcher keeps
	// feeding it, and the user can later return to the fork and
	// see live progress.
	if (_foregroundIsMirror) {
		auto job = std::make_shared<BackgroundJob>();
		job->streamRequestId.clear();
		job->sidebarChatId = _currentChatId;
		job->isMirror = true;
		job->mirrorParentChatId = _mirrorParentChatId;
		for (const auto &m : _chatIndex) {
			if (m.id == _currentChatId) {
				job->chatDisplayName = m.name;
				break;
			}
		}
		job->displayLog = _displayLog;
		job->contextLog = _contextLog;
		job->lastJobStartIdx = _lastJobStartIdx;
		job->streamingThought = _streamingThoughtText;
		job->thoughtStartMs = _thoughtBlockStartMs;
		job->streamingResponse = _streamingResponseText;
		job->actionShown = _actionShownThisTurn;
		for (const auto &g : _activeGreps) {
			job->activeGreps.append({ g.query, g.target });
		}
		if (_draftingBubble && _draftingBubble->isVisible()) {
			job->phase = JobPhase::Drafting;
		} else if (!_activeGreps.empty()) {
			job->phase = JobPhase::Grepping;
		} else if (_routingBubble && _routingBubble->isVisible()) {
			job->phase = JobPhase::Routing;
		} else {
			job->phase = JobPhase::Idle;
		}
		_backgroundJobs[_currentChatId] = job;
		// Foreground will be torn down by `loadChat` after we
		// return; the mirror entry in `_streamMirrors` already
		// references this chat ID so events keep landing here.
		_loading = false;
		toggleStopMode(false);
		removeThinkingBubble();
		removeRoutingIndicator();
		removeDraftingIndicator();
		closeActiveExplorationOnError();
		_streamingThoughtTimer.cancel();
		_grepDotsTimer.cancel();
		_activeGreps.clear();
		_streamingThoughtBubble = nullptr;
		_streamingThoughtLabel = nullptr;
		_streamingThoughtHeader = nullptr;
		_streamingThoughtChevron = nullptr;
		_streamingResponseBubble = nullptr;
		_streamingResponseLabel = nullptr;
		_streamingThoughtText.clear();
		_streamingResponseText.clear();
		_foregroundIsMirror = false;
		_mirrorParentChatId.clear();
		return;
	}

	if (_streamRequestId.isEmpty()) return;

	auto job = std::make_shared<BackgroundJob>();
	job->streamRequestId = _streamRequestId;
	job->sidebarChatId = _currentChatId;

	for (const auto &m : _chatIndex) {
		if (m.id == _currentChatId) {
			job->chatDisplayName = m.name;
			break;
		}
	}

	job->displayLog = _displayLog;
	job->contextLog = _contextLog;
	job->lastJobStartIdx = _lastJobStartIdx;
	job->streamingThought = _streamingThoughtText;
	job->thoughtStartMs = _thoughtBlockStartMs;
	job->streamingResponse = _streamingResponseText;
	job->actionShown = _actionShownThisTurn;
	job->activeGreps.clear();
	for (const auto &g : _activeGreps) {
		job->activeGreps.append({ g.query, g.target });
	}

	if (_draftingBubble && _draftingBubble->isVisible()) {
		job->phase = JobPhase::Drafting;
	} else if (!_activeGreps.empty()) {
		job->phase = JobPhase::Grepping;
	} else if (_routingBubble && _routingBubble->isVisible()) {
		job->phase = JobPhase::Routing;
	} else {
		job->phase = JobPhase::Idle;
	}

	_backgroundJobs[_currentChatId] = job;

	_streamRequestId.clear();
	_loading = false;
	toggleStopMode(false);
	removeThinkingBubble();
	removeRoutingIndicator();
	removeDraftingIndicator();
	closeActiveExplorationOnError();
	_streamingThoughtTimer.cancel();
	_grepDotsTimer.cancel();
	_activeGreps.clear();
	_streamingThoughtBubble = nullptr;
	_streamingThoughtLabel = nullptr;
	_streamingThoughtHeader = nullptr;
	_streamingThoughtChevron = nullptr;
	_streamingResponseBubble = nullptr;
	_streamingResponseLabel = nullptr;
	_streamingThoughtText.clear();
	_streamingResponseText.clear();
}

void Sidebar::reattachFromBackground(const std::shared_ptr<BackgroundJob> &job) {
	for (const auto &p : job->displayLog) {
		if (!p.second.isEmpty()) {
			appendToLog(p.first, p.second);
		}
	}
	// Same replay safety as loadChat: a still-running background job
	// may not have emitted the exploration_end marker yet, leaving the
	// replay loop with an open wrapper at the end. Reset so the next
	// live event isn't accidentally routed into it.
	_replayActiveWrapperIdx = -1;
	_contextLog = job->contextLog;
	_lastJobStartIdx = job->lastJobStartIdx;

	// Settle the replayed (committed) part from _displayLog before the live
	// streaming state is rebuilt below — same reason as loadChat: the
	// incremental replay never re-derives positions, so wrappers/pool drift and
	// turn frames mis-size. Live widgets added after this place themselves from
	// _logHeight, which this leaves correct. Re-measure first so heights match
	// the current column width (stale replay heights left the frame too tall).
	remeasureAllEntries();
	updatePool();
	recountSpacer();
	refreshContextEstimate();

	if (job->pendingAction.has_value()) {
		const auto &pa = *job->pendingAction;
		PendingActionData pad;
		pad.actionType = pa.actionType;
		pad.targetChatId = pa.targetChatId;
		pad.targetChatName = pa.targetChatName;
		pad.messageText = pa.messageText;
		pad.resolvedDisplayName = pa.resolvedDisplayName;
		auto diskData = ChatStorage::LoadChat(_currentChatId);
		diskData.pendingAction = pad;
		ChatStorage::SaveChat(diskData);

		_chatJobStatuses[job->sidebarChatId] = ChatJobStatus::Hitl;
		updateBadge();
		_loading = true;
		toggleStopMode(true);
	}

	if (!job->finished) {
		// Mirrors don't own the underlying RPC stream — they
		// piggy-back on the parent's via `_streamMirrors`. We mark
		// the foreground as a mirror so stop / edit / start-over
		// take the unlink path instead of cancelling the parent's
		// stream by accident; the field is also what the dispatcher
		// in `startChatRpcStream` checks before deciding to route
		// events through the foreground path.
		_foregroundIsMirror = job->isMirror;
		if (job->isMirror) {
			_mirrorParentChatId = job->mirrorParentChatId;
			_streamRequestId.clear();
		} else {
			_mirrorParentChatId.clear();
			_streamRequestId = job->streamRequestId;
		}
		_loading = true;
		toggleStopMode(true);
		_actionShownThisTurn = job->actionShown;

		if (!job->streamingThought.isEmpty()) {
			_streamingThoughtText = job->streamingThought;
			createStreamingBubble(true);
			if (_streamingThoughtLabel) {
				_streamingThoughtLabel->setText(_streamingThoughtText);
				const auto w = availableTextWidth();
				_streamingThoughtLabel->resizeToWidth(w);
				_streamingThoughtBubble->resize(w, _streamingThoughtLabel->height());
			}
		}
		if (!job->streamingResponse.isEmpty()) {
			_streamingResponseText = job->streamingResponse;
			createStreamingBubble(false);
			if (_streamingResponseLabel) {
				_streamingResponseLabel->setText(_streamingResponseText);
				const auto w = availableTextWidth();
				_streamingResponseLabel->resizeToWidth(w);
				_streamingResponseBubble->resize(w, _streamingResponseLabel->height());
			}
		}

		const auto skipPhase = job->pendingAction.has_value();
		if (!skipPhase && job->phase == JobPhase::Routing && !_routingBubble) {
			_routingBubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
			_routingLabel = Ui::CreateChild<Ui::FlatLabel>(
				_routingBubble, u"planning next moves."_q, st::mimicryLogSystem);
			_routingLabel->resizeToWidth(availableTextWidth());
			_routingLabel->moveToLeft(0, 0);
			_routingLabel->show();
			_routingBubble->resize(availableTextWidth(), _routingLabel->height());
			_routingBubble->moveToLeft(contentLeftOffset(), _logHeight + kMsgSpacing);
			_routingBubble->show();
			_logHeight = _routingBubble->y() + _routingBubble->height();
			_routingDots = 1;
			_routingTimer.setCallback([this] {
				if (!_routingLabel) return;
				_routingDots = (_routingDots % 3) + 1;
				_routingLabel->setText(u"planning next moves"_q + QString(_routingDots, u'.'));
			});
			_routingTimer.callEach(400);
		} else if (!skipPhase && job->phase == JobPhase::Grepping && !job->activeGreps.isEmpty()) {
			// Recreate one grep widget per FIFO entry; widgets stack
			// vertically with the same kMsgSpacing the live path uses.
			// Each goes into `_activeGreps` so subsequent `grep_done`
			// events can pop them in the same FIFO order.
			for (const auto &qt : job->activeGreps) {
				auto *grepBubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
				grepBubble->installEventFilter(this);
				auto *grepLabel = Ui::CreateChild<Ui::FlatLabel>(
					grepBubble,
					u"grepping '%1' in %2..."_q.arg(qt.first, qt.second),
					st::mimicryLogSystem);
				grepLabel->setSelectable(true);
				grepLabel->installEventFilter(this);
				grepLabel->resizeToWidth(availableTextWidth());
				grepLabel->moveToLeft(0, 0);
				grepLabel->show();
				grepBubble->resize(availableTextWidth(), grepLabel->height());
				grepBubble->moveToLeft(contentLeftOffset(), _logHeight + kMsgSpacing);
				grepBubble->show();
				_logHeight = grepBubble->y() + grepBubble->height();

				ActiveGrep entry;
				entry.label = grepLabel;
				entry.query = qt.first;
				entry.target = qt.second;
				_activeGreps.push_back(std::move(entry));
			}
			_grepDots = 3;
			_grepDotsTimer.setCallback([this] {
				if (_activeGreps.empty()) return;
				_grepDots = (_grepDots % 3) + 1;
				const auto dots = QString(u"."_q).repeated(_grepDots);
				for (const auto &g : _activeGreps) {
					if (!g.label) continue;
					g.label->setText(
						u"grepping '%1' in %2"_q.arg(g.query, g.target) + dots);
				}
			});
			_grepDotsTimer.callEach(500);
		} else if (!skipPhase && job->phase == JobPhase::Drafting && !_draftingBubble) {
			_draftingBubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
			_draftingLabel = Ui::CreateChild<Ui::FlatLabel>(
				_draftingBubble, u"drafting the message."_q, st::mimicryLogSystem);
			_draftingLabel->setAttribute(Qt::WA_TransparentForMouseEvents, true);
			_draftingLabel->resizeToWidth(availableTextWidth());
			_draftingLabel->moveToLeft(0, 0);
			_draftingLabel->show();
			_draftingBubble->resize(availableTextWidth(), _draftingLabel->height());
			_draftingBubble->moveToLeft(contentLeftOffset(), _logHeight + kMsgSpacing);
			_draftingBubble->show();
			_logHeight = _draftingBubble->y() + _draftingBubble->height();
			_draftingDots = 1;
			_draftingTimer.setCallback([this] {
				if (!_draftingLabel) return;
				_draftingDots = (_draftingDots % 3) + 1;
				_draftingLabel->setText(u"drafting the message"_q + QString(u"."_q).repeated(_draftingDots));
			});
			_draftingTimer.callEach(500);
		}
	}

	const auto status = _chatJobStatuses.value(job->sidebarChatId, ChatJobStatus::None);
	if (status == ChatJobStatus::Done || status == ChatJobStatus::Error) {
		_chatJobStatuses[job->sidebarChatId] = ChatJobStatus::None;
		updateBadge();
	}

	relayoutLog();
	recountSpacer();
	scheduleScrollToBottom(true);

	_userWasAtBottom = true;
	relayoutLog();
	scheduleScrollToBottom(true);
}

void Sidebar::updateBadge() {
	int count = 0;
	bool hasHitl = false;
	bool hasError = false;
	for (auto it = _chatJobStatuses.begin(); it != _chatJobStatuses.end(); ++it) {
		if (it.value() != ChatJobStatus::None) {
			++count;
			if (it.value() == ChatJobStatus::Hitl) hasHitl = true;
			if (it.value() == ChatJobStatus::Error) hasError = true;
		}
	}
	_badgeCount = count;
	_badgeHasHitl = hasHitl;
	_badgeHasError = hasError;
	if (_badgeOverlay) {
		_badgeOverlay->setVisible(count > 0);
		_badgeOverlay->update();
	}
	if (_panelVisible) {
		rebuildPanelChatList();
	}

	bool indexDirty = false;
	for (auto &m : _chatIndex) {
		const auto s = static_cast<int>(_chatJobStatuses.value(m.id, ChatJobStatus::None));
		if (m.jobStatus != s) {
			m.jobStatus = s;
			indexDirty = true;
		}
	}
	if (indexDirty) {
		ChatStorage::SaveIndex(_chatIndex);
	}
}


void Sidebar::startChatRpcStream(
		const QJsonObject &body,
		Fn<void(const QString &)> onResponse,
		Fn<void()> onError) {
	_onStreamResponse = std::move(onResponse);
	_onStreamError = std::move(onError);
	const auto sidebarUuid = _currentChatId;

	QPointer<Sidebar> weakThis(this);

	_streamingThoughtBubble = nullptr;
	_streamingThoughtLabel = nullptr;
	_streamingResponseBubble = nullptr;
	_streamingResponseLabel = nullptr;
	_streamingThoughtText.clear();
	_streamingResponseText.clear();
	_thoughtBlockStartMs = QDateTime::currentMSecsSinceEpoch();
	_pendingThoughtContent = nullptr;
	_pendingThoughtText.clear();
	_expectNewThoughtBlock = false;
	_pendingThoughtClose = false;
	_actionShownThisTurn = false;
	_actionStreamBuffer.clear();

	_streamRequestId = Mimicry::Rpc::CallStreaming(
		u"chat.send"_q,
		body,
		u"chat.event"_q,
		[=](QJsonObject params) {
			if (!weakThis) return;

			// Parent dispatch: foreground path when the user is
			// currently looking at the originating chat, background
			// path otherwise.
			if (sidebarUuid == weakThis->_currentChatId) {
				processForegroundEvent(params);
			} else {
				processBackgroundEvent(sidebarUuid, params);
			}

			// Step 9: fan the same event into every panel-fork
			// mirror that's tracking this stream. Running after the
			// parent dispatch keeps any paint-order assumptions
			// (the parent's UI updates first) intact.
			weakThis->dispatchToStreamMirrors(sidebarUuid, params);
		},
		[=](QJsonValue result, QString error) {
			if (!weakThis) {
				return;
			}

			const auto statusStr = result.isObject()
				? result.toObject().value(u"status"_q).toString()
				: QString();
			const auto wasCancelled = (statusStr == u"cancelled"_q);

			if (sidebarUuid != weakThis->_currentChatId) {
				const auto hasError = !error.isEmpty() && !wasCancelled;
				handleBackgroundFinished(sidebarUuid, hasError);
				return;
			}

			const int savedScrollY = _scroll->scrollTop();
			removeThinkingBubble();
			removeRoutingIndicator();
			removeDraftingIndicator();
			closeActiveExplorationOnError();
			_grepDotsTimer.cancel();
			_activeGreps.clear();
			if (_streamingThoughtBubble) {
				_logHeight = finalizeStreamingThought() + kMsgSpacing;
			}
			if (flushStreamingResponseToPool()) {
				// Persist immediately — even on error/cancel paths, whatever
				// streamed before the interruption belongs on disk so the user
				// sees it on next open.
				saveCurrentChat();
			} else if (_streamingResponseBubble) {
				_streamingResponseBubble->deleteLater();
				_streamingResponseBubble = nullptr;
				_streamingResponseLabel = nullptr;
				_streamingResponseText.clear();
			}
			if (wasCancelled) {
				_lastGenerationAborted = true;
			}
			_streamRequestId.clear();
			if (findActionPendingIndex() >= 0) {
				_loading = true;
				toggleStopMode(true);
			} else {
				_loading = false;
				toggleStopMode(false);
			}
			updateLayout();
			// Re-run the turn-frame pass now that `_loading` is false so
			// the just-finished (last) turn stamps its `endMs` — that's
			// what gates the hover footer (time + 3-dot menu) visible.
			recountSpacer();
			// Persist this turn's response time so "Responded in X.Xs"
			// survives a reload — the AiTurn timestamps are session-only.
			// Keyed by the turn's user entry; mirrored as a UI-only
			// "responded" marker so the saved log carries it.
			// "Responded in X.Xs" = the full wall-clock the user waited:
			// from message-sent to done. (The "establishing connection"
			// indicator separately shows where the early part of that went.)
			if (!wasCancelled && _requestStartMs > 0) {
				const double sec = (QDateTime::currentMSecsSinceEpoch()
					- _requestStartMs) / 1000.0;
				int uidx = -1;
				for (int i = _logEntries.size(); i-- > 0;) {
					if (_logEntries[i].role == u"user"_q) { uidx = i; break; }
				}
				if (uidx >= 0) {
					_turnDurationSec[uidx] = sec;
					_displayLog.append(
						{ u"responded"_q, QString::number(sec, 'f', 1) });
				}
			}
			// Persist the now-cleared in-flight id so reopening this chat
			// doesn't try to re-resume an already-finished job.
			saveCurrentChat();

			const auto resultObj = result.toObject();
			if (!resultObj.isEmpty() && resultObj.contains(u"error"_q)) {
				processForegroundEvent(resultObj);
			}

			const auto hasError = !wasCancelled && !error.isEmpty();
			if (hasError) {
				if (_onStreamError) _onStreamError();
				_errorBanner->show();
				_errorBanner->raise();
				updateLayout();
			} else {
				if (_streamingResponseBubble) {
					_logHeight = _streamingResponseBubble->y() + _streamingResponseBubble->height();
				} else if (_streamingThoughtBubble) {
					_logHeight = _streamingThoughtBubble->y() + _streamingThoughtBubble->height();
				}
			}
			if (hasError) {
				_logHeight = _totalLogHeight;
				relayoutLog();
				recountSpacer();
				updateCardsPhysics();
			}
			_scroll->scrollToY(savedScrollY);
			crl::on_main(this, [=] { _scroll->scrollToY(savedScrollY); });
			processQueue();
		});
}

void Sidebar::resumeForegroundJob(const QString &requestId) {
	if (requestId.isEmpty()) return;
	LOG(("Mimicry SW: resume start rid=%1 chat=%2").arg(requestId).arg(_currentChatId));

	// Reattach the foreground view to a server-side job that kept running while
	// we were away. Replay its buffered events to rebuild the in-progress turn,
	// then keep streaming live — deduping the snapshot/live overlap by `seq`.
	_streamRequestId = requestId;
	_maxRenderedSeq = -1;
	_loading = true;
	toggleStopMode(true);
	appendThinkingBubble();

	const auto chatId = _currentChatId;
	const auto rid = requestId;
	QPointer<Sidebar> weak(this);

	const auto finalize = [weak, chatId, rid] {
		if (!weak || weak->_currentChatId != chatId) return;
		// StopListening erases the listener that owns this very lambda, freeing
		// our captures (`weak`, `rid`). So do all work through `weak` first,
		// copy `rid` to the stack, and call StopListening LAST — touching no
		// capture afterwards. (The prior order — StopListening first, then
		// dereferencing the freed `weak` QPointer — was a use-after-free that
		// crashed at turn completion of a resumed turn.)
		const auto ridCopy = rid;
		if (weak->_streamRequestId == rid) {
			weak->removeThinkingBubble();
			weak->removeRoutingIndicator();
			weak->removeDraftingIndicator();
			weak->_loading = false;
			weak->toggleStopMode(false);
			weak->_streamRequestId.clear();
			// Re-run the turn-frame pass now that `_loading` is false so the
			// just-finished turn stamps its `endMs` — that's what gates the
			// hover footer (response time + 3-dot menu) visible.
			weak->updateLayout();
			weak->recountSpacer();
			weak->saveCurrentChat();
		}
		Mimicry::Rpc::StopListening(ridCopy);
	};

	const auto feed = [weak, chatId, rid, finalize](QJsonObject ev) {
		if (!weak || weak->_currentChatId != chatId) return;
		if (weak->_streamRequestId != rid) return;
		const auto seq = ev.value(u"seq"_q).toInt(-1);
		if (seq >= 0 && seq <= weak->_maxRenderedSeq) return;  // already rendered
		if (seq >= 0) weak->_maxRenderedSeq = seq;
		weak->processForegroundEvent(ev);
		if (ev.value(u"type"_q).toString() == u"done"_q) finalize();
	};

	QJsonObject p;
	// Resume must re-bind to the job's OWN account, not the (possibly
	// drifted) global active account — same isolation rule as chat.send.
	p[u"account_id"_q] = static_cast<double>(
		(_accountId != 0) ? _accountId : Context::ActiveAccount());

	Mimicry::Rpc::ResumeStreaming(
		rid, p, u"chat.event"_q, feed,
		[weak, chatId, rid, feed, finalize](QJsonValue result, QString error) {
			if (!weak || weak->_currentChatId != chatId) return;
			LOG(("Mimicry SW: resume snapshot err=%1 status=%2 n=%3")
				.arg(error.isEmpty() ? QString("none") : error)
				.arg(result.toObject().value(u"status"_q).toString())
				.arg(result.toObject().value(u"events"_q).toArray().size()));
			if (!error.isEmpty()) { finalize(); return; }
			const auto obj = result.toObject();
			if (obj.value(u"status"_q).toString() == u"unknown"_q) {
				finalize();  // server no longer has the job (reaped / restarted)
				return;
			}
			const auto evs = obj.value(u"events"_q).toArray();
			for (const auto &e : evs) {
				feed(e.toObject());
			}
			// If the job already finished, the buffer carried "done" and `feed`
			// finalized. If still running, the live tail keeps streaming — re-seat
			// it flush against the rebuilt turn (the replay anchored it off the
			// inflated currentVisibleLogBottom spacing, leaving a visible gap).
			if (weak && weak->_streamRequestId == rid) {
				// The replay placed pooled entries off the inflated
				// currentVisibleLogBottom spacing. Recompute the layout cleanly
				// (footer reserve is now correctly omitted mid-stream) and
				// re-seat the live tail so the rebuilt turn is evenly spaced.
				if (!weak->_explorationActive) {
					weak->remeasureAllEntries();
					weak->relayoutLog();
				}
				weak->reseatStreamingTail();
				weak->recountSpacer();
			}
		});
}

void Sidebar::reseatStreamingTail() {
	const auto bubble = _streamingResponseBubble;
	if (!bubble || bubble->parentWidget() != _logInner) return;
	// True bottom of the content above the live response bubble — every visible
	// direct child except the bubble itself, the spacer/measure helpers and the
	// (already-finalized) streaming thought. We deliberately avoid
	// currentVisibleLogBottom(): it adds qMax(4, width*0.022) on top of
	// _totalLogHeight's own trailing spacing, which is exactly the inflated gap
	// we're here to correct. A single kMsgSpacing below this matches the turn.
	int contentBottom = 0;
	for (auto *child : _logInner->children()) {
		auto *w = qobject_cast<QWidget*>(child);
		if (!w || !w->isVisible()) continue;
		if (w == bubble || w == _bottomSpacer || w == _measureBubble) continue;
		if (w == _streamingThoughtBubble) continue;
		contentBottom = qMax(contentBottom, w->y() + w->height());
	}
	if (contentBottom <= 0) return;
	const int targetY = contentBottom + kMsgSpacing;
	if (bubble->y() > targetY + 1) {  // only tighten an inflated gap, never push down
		bubble->move(bubble->x(), targetY);
		_logHeight = targetY + bubble->height();
		recountSpacer();
	}
}

void Sidebar::onSend() {
	const auto text = _input->getLastText().trimmed();
	if (text.isEmpty()) return;

	if (_loading) {
		_messageQueue.append(text);
		_input->clear();
		persistQueueToDisk();
		updateQueueLabel();
		return;
	}

	if (_lastGenerationAborted) {
		QWidget *toDelete = nullptr;
		bool hadStreamingBubble = false;
		if (_streamingResponseBubble) {
			toDelete = _streamingResponseBubble;
			_streamingResponseBubble = nullptr;
			_streamingResponseLabel = nullptr;
			hadStreamingBubble = true;
		} else {
			int lastAssistIdx = -1;
			for (int i = _contextLog.size(); i-- > 0;) {
				if (_contextLog[i].first == u"assistant"_q) {
					lastAssistIdx = i;
					break;
				}
			}
			if (lastAssistIdx >= 0) {
				QVector<QWidget*> ordered;
				for (auto *child : _logInner->children()) {
					auto *w = qobject_cast<QWidget*>(child);
					if (!w || !w->isVisible()) continue;
					if (w == _bottomSpacer) continue;
					bool skip = false;
					for (auto &ct : _collapsibleThoughts) {
						if (ct.row == w) { skip = true; break; }
					}
					if (skip || w == _thinkingBubble || w == _streamingThoughtBubble) continue;
					for (auto &c : _userCards) {
						if (c.anchor == w) { skip = true; break; }
					}
					if (skip) continue;
					ordered.append(w);
				}
				std::sort(ordered.begin(), ordered.end(), [](QWidget *a, QWidget *b) {
					return a->y() < b->y();
				});
				int uiOrd = 0;
				for (int i = 0; i <= lastAssistIdx; ++i) {
					if (_contextLog[i].first == u"user"_q || _contextLog[i].first == u"assistant"_q) uiOrd++;
				}
				int seen = 0;
				for (auto *w : ordered) {
					seen++;
					if (seen == uiOrd && _contextLog[lastAssistIdx].first == u"assistant"_q) {
						toDelete = w;
						break;
					}
				}
			}
		}
		if (toDelete) {
			if (!hadStreamingBubble) {
				for (int i = _displayLog.size() - 1; i >= 0; --i) {
					if (_displayLog[i].first == u"assistant"_q) {
						_displayLog.remove(i);
						break;
					}
				}
				for (int i = _contextLog.size() - 1; i >= 0; --i) {
					if (_contextLog[i].first == u"assistant"_q) {
						_contextLog.remove(i);
						break;
					}
				}
			}
			for (auto it = _collapsibleThoughts.begin(); it != _collapsibleThoughts.end();) {
				if (it->row == toDelete) {
					it = _collapsibleThoughts.erase(it);
				} else {
					++it;
				}
			}
			toDelete->deleteLater();
		}
		_logHeight = 0;
		for (auto *child : _logInner->children()) {
			if (auto *w = qobject_cast<QWidget*>(child)) {
				if (w->isVisible() && w != _bottomSpacer) {
					_logHeight = qMax(_logHeight, w->y() + w->height());
				}
			}
		}
		_logHeight += kMsgSpacing;
		_logInner->resize(_logInner->width(), qMax(_logHeight, _scroll->height()));
		relayoutLog();
		_lastGenerationAborted = false;
	}

	_loading = true;
	_input->clear();

	if (_contextLog.isEmpty()) {
		bool isNewChat = false;
		for (const auto &m : _chatIndex) {
			if (m.id == _currentChatId) {
				isNewChat = (m.name == u"New chat"_q);
				break;
			}
		}
		if (isNewChat) {
			requestChatName(text);
		}
	}

	sendRequest(text);
}

void Sidebar::sendRequest(const QString &message) {
	if (!_streamRequestId.isEmpty()) {
		Mimicry::Rpc::CancelStreaming(_streamRequestId);
		_streamRequestId.clear();
	}
	removeRoutingIndicator();
	removeDraftingIndicator();
	closeActiveExplorationOnError();
	_streamingThoughtTimer.cancel();
	_grepDotsTimer.cancel();
	_activeGreps.clear();
	_streamingThoughtBubble = nullptr;
	_streamingThoughtLabel = nullptr;
	_streamingThoughtHeader = nullptr;
	_streamingThoughtChevron = nullptr;
	_streamingResponseBubble = nullptr;
	_streamingResponseLabel = nullptr;
	_streamingThoughtText.clear();
	_streamingResponseText.clear();
	if (findActionPendingIndex() >= 0) {
		declinePendingAction();
	}
	// Remove "New conversation started." if it's the only entry.
	if (_displayLog.size() == 1
		&& _displayLog[0].first == u"system"_q
		&& _displayLog[0].second.startsWith(u"New conversation"_q)) {
		clearLog();
	}

	_loading = true;
	_lastSendWasResend = false;
	appendToLog(u"user"_q, message);
	// The message just entered the conversation, so the prior turn's real
	// server count is now stale. Drop to the estimate (which includes this
	// message) until the server reports the new turn's real usage — and if
	// the turn errors out before that, the ring still reflects the message.
	_ctxReal = false;
	refreshContextEstimate();
	saveCurrentChat();
	toggleStopMode(true);
	appendThinkingBubble();

	sendChatRequestStream(message,
		[=](const QString &) {},
		[=](const QString &) {},
		[=] {});
}

void Sidebar::processQueue() {
	if (!_messageQueue.isEmpty() && !_loading) {
		const auto next = _messageQueue.takeFirst();
		persistQueueToDisk();
		sendRequest(next);
	}
	updateQueueLabel();
}

void Sidebar::persistQueueToDisk() {
	if (!_currentChatId.isEmpty()) {
		ChatStorage::SaveQueuedMessages(_currentChatId, _messageQueue);
	}
}

void Sidebar::updateQueueLabel() {
	if (!_queueCountLabel) return;
	const auto count = _messageQueue.size();
	if (count > 0) {
		_queueCountLabel->setText(u"%1 queued"_q.arg(count));
		_queueCountLabel->resizeToNaturalWidth(width() / 2);
		_queueCountLabel->show();
	} else {
		_queueCountLabel->hide();
	}
	updateLayout();
}

void Sidebar::onGenerate() {
	if (_loading) return;
	_loading = true;
	toggleStopMode(true);

	const auto chatTitle = currentChatName();
	const auto userName = currentUserName();
	const auto instruction = u"Generate the next message I (as \"%1\") should send to \"%2\" in our Telegram chat. Output ONLY the raw message text."_q.arg(userName, chatTitle);

	sendChatRequestStream(instruction,
		[=](const QString &) {},
		[=](const QString &response) {
			TextWithTags textWithTags;
			textWithTags.text = response;
			if (_historyWidget) _historyWidget->mimicrySetFieldText(textWithTags);
		},
		[=] {
			_loading = false;
			toggleStopMode(false);
		},
		false);
}

void Sidebar::appendThinkingBubble() {
	removeThinkingBubble();
	const auto w = availableTextWidth();
	_thinkingBubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
	_thinkingDots = 1;
	_thinkingLabel = Ui::CreateChild<Ui::FlatLabel>(
		_thinkingBubble, u"establishing connection."_q, st::mimicryLogThought);
	_thinkingLabel->resizeToWidth(w);
	_thinkingLabel->moveToLeft(0, 0);
	_thinkingLabel->show();
	_thinkingBubble->resize(w, _thinkingLabel->height());
	_thinkingBubble->moveToLeft(contentLeftOffset(), _logHeight + kMsgSpacing);
	_thinkingBubble->show();
	_logHeight = _thinkingBubble->y() + _thinkingBubble->height();
	recountSpacer();
	_thinkingTimer.callEach(150);
	updateMimicryThemeColors();
}

void Sidebar::createStreamingBubble(bool isThought) {
	const auto savedScrollY = _scroll->scrollTop();
	// Thought bubbles nest inside the exploration wrapper while one is
	// active; assistant response bubbles always live in _logInner since
	// they appear after exploration_end at the earliest.
	auto *parent = (isThought ? currentBubbleParent() : static_cast<QWidget*>(_logInner));
	const auto w = textWidthForParent(parent);
	auto bubble = Ui::CreateChild<Ui::RpWidget>(parent);
	bubble->move(0, 999999);

	if (isThought) {
		// Build header + chevron + content. The header shows a live
		// "Thinking for X.Xs" timer so the user gets immediate feedback
		// that the model is thinking, and a chevron to collapse the
		// streaming text mid-generation if the body is too noisy.
		// Cursor model: only the header strip + chevron are clickable
		// (PointingHand); the body label is selectable so the user can
		// pick text out of it (IBeam over glyphs, default elsewhere).
		// The bubble itself stays Arrow — it's just a layout container.
		bubble->installEventFilter(this);

		_streamingThoughtHeader = Ui::CreateChild<Ui::FlatLabel>(
			bubble, u"Thinking for 0.0s "_q, st::mimicryLogThought);
		_streamingThoughtHeader->setCursor(Qt::PointingHandCursor);
		_streamingThoughtHeader->installEventFilter(this);
		_streamingThoughtHeader->show();

		_streamingThoughtChevron = Ui::CreateChild<Ui::IconButton>(
			bubble, st::mimicryThoughtChevron);
		_streamingThoughtChevron->setIconOverride(
			&st::mimicryThoughtChevronExpanded,
			&st::mimicryThoughtChevronExpanded);
		_streamingThoughtChevron->installEventFilter(this);
		_streamingThoughtChevron->show();

		auto label = Ui::CreateChild<Ui::FlatLabel>(
			bubble, QString(), st::mimicryLogThought);
		label->setSelectable(true);
		label->installEventFilter(this);
		label->resizeToWidth(w);
		label->show();

		_streamingThoughtBubble = bubble;
		_streamingThoughtLabel = label;
		_streamingThoughtCollapsed = false;
		_streamingThoughtFrozen = false;
		_thoughtBlockStartMs = QDateTime::currentMSecsSinceEpoch();

		layoutStreamingThoughtBubble();
		bubble->moveToLeft(contentXForBubble(parent), nextYForBubble());

		_streamingThoughtTimer.setCallback([this] { updateStreamingThoughtHeader(); });
		_streamingThoughtTimer.callEach(150);
	} else {
		auto label = Ui::CreateChild<Ui::FlatLabel>(
			bubble, QString(), st::mimicryLogAssistant);
		label->setSelectable(true);
		label->installEventFilter(this);
		label->resizeToWidth(w);
		label->moveToLeft(0, 0);
		label->show();

		bubble->resize(w, label->height());
		bubble->moveToLeft(contentXForBubble(parent), _logHeight + kMsgSpacing);

		_streamingResponseBubble = bubble;
		_streamingResponseLabel = label;
	}

	bubble->show();

	if (isThought) {
		bumpYForBubble(bubble->y() + bubble->height());
	} else {
		_logHeight = bubble->y() + bubble->height();
	}

	recountSpacer();
	updateMimicryThemeColors();

	_scroll->scrollToY(savedScrollY);
	crl::on_main(this, [=] { _scroll->scrollToY(savedScrollY); });
}

void Sidebar::layoutStreamingThoughtBubble() {
	if (!_streamingThoughtBubble) return;
	const auto w = textWidthForParent(_streamingThoughtBubble->parentWidget());
	const auto chevronW = _streamingThoughtChevron
		? _streamingThoughtChevron->width()
		: 0;
	if (_streamingThoughtHeader) {
		_streamingThoughtHeader->resizeToWidth(qMax(1, w - chevronW - 8));
		_streamingThoughtHeader->moveToLeft(0, 0);
	}
	const auto headerH = _streamingThoughtHeader
		? _streamingThoughtHeader->height()
		: 0;
	if (_streamingThoughtChevron && _streamingThoughtHeader) {
		_streamingThoughtChevron->moveToLeft(
			_streamingThoughtHeader->naturalWidth() + 4,
			(headerH - _streamingThoughtChevron->height()) / 2 + 1);
	}
	if (_streamingThoughtLabel) {
		_streamingThoughtLabel->resizeToWidth(w);
		_streamingThoughtLabel->moveToLeft(0, headerH + 2);
		if (_streamingThoughtCollapsed) {
			_streamingThoughtLabel->hide();
		} else {
			_streamingThoughtLabel->show();
		}
	}
	int totalH = headerH;
	if (!_streamingThoughtCollapsed && _streamingThoughtLabel) {
		totalH += 2 + _streamingThoughtLabel->height();
	}
	_streamingThoughtBubble->resize(w, qMax(1, totalH));
}

void Sidebar::updateStreamingThoughtHeader() {
	if (!_streamingThoughtHeader || !_streamingThoughtBubble) return;
	if (_streamingThoughtFrozen) return;
	if (_thoughtBlockStartMs == 0) return;
	const auto elapsed = (QDateTime::currentMSecsSinceEpoch() - _thoughtBlockStartMs) / 1000.0;
	const auto secStr = QString::number(elapsed, 'f', 1);
	_streamingThoughtHeader->setText(u"Thinking for "_q + secStr + u"s "_q);
	layoutStreamingThoughtBubble();
}

void Sidebar::toggleStreamingThoughtCollapsed() {
	if (!_streamingThoughtBubble) return;
	_streamingThoughtCollapsed = !_streamingThoughtCollapsed;
	if (_streamingThoughtChevron) {
		_streamingThoughtChevron->setIconOverride(
			_streamingThoughtCollapsed
				? &st::mimicryThoughtChevronCollapsed
				: &st::mimicryThoughtChevronExpanded,
			_streamingThoughtCollapsed
				? &st::mimicryThoughtChevronCollapsed
				: &st::mimicryThoughtChevronExpanded);
	}
	layoutStreamingThoughtBubble();
	bumpYForBubble(
		_streamingThoughtBubble->y()
			+ _streamingThoughtBubble->height());
}

void Sidebar::freezeStreamingThoughtHeader() {
	// Called when the streaming thought is finalized in-place (inside an
	// exploration wrapper). We stop the timer and switch the header to
	// the past-tense form so the running indicator becomes a static
	// label that reads "Thought for X.Xs".
	if (!_streamingThoughtHeader || _streamingThoughtFrozen) return;
	_streamingThoughtFrozen = true;
	_streamingThoughtTimer.cancel();
	const auto elapsed = _thoughtBlockStartMs > 0
		? (QDateTime::currentMSecsSinceEpoch() - _thoughtBlockStartMs) / 1000.0
		: 0.0;
	const auto secStr = QString::number(elapsed, 'f', 1);
	_streamingThoughtHeader->setText(u"Thought for "_q + secStr + u"s "_q);
	layoutStreamingThoughtBubble();
}

void Sidebar::createCollapsibleThoughtRow(double elapsedSeconds) {
	const auto thoughtY = _streamingThoughtBubble ? _streamingThoughtBubble->y() : (_logHeight + kMsgSpacing);
	const auto w = availableTextWidth();

	auto row = Ui::CreateChild<Ui::RpWidget>(_logInner);
	row->moveToLeft(contentLeftOffset(), thoughtY);

	_lastThoughtSeconds = elapsedSeconds;
	const auto secStr = QString::number(elapsedSeconds, 'f', 1);
	auto summary = Ui::CreateChild<Ui::FlatLabel>(row, u"Thought for "_q + secStr + u"s "_q, st::mimicryLogThought);
	summary->setCursor(Qt::PointingHandCursor);
	summary->installEventFilter(this);
	summary->resizeToWidth(qMax(1, w - 20));
	summary->moveToLeft(0, 0);
	summary->show();

	auto chevron = Ui::CreateChild<Ui::IconButton>(row, st::mimicryThoughtChevron);
	chevron->setIconOverride(&st::mimicryThoughtChevronCollapsed, &st::mimicryThoughtChevronCollapsed);
	chevron->installEventFilter(this);
	chevron->moveToLeft(
		summary->naturalWidth() + 4,
		(summary->height() - chevron->height()) / 2 + 1);
	chevron->show();

	auto content = Ui::CreateChild<Ui::FlatLabel>(row, _streamingThoughtText, st::mimicryLogThought);
	content->setSelectable(true);
	content->installEventFilter(this);
	content->resizeToWidth(w);
	content->moveToLeft(0, summary->height() + 2);
	content->hide();

	row->resize(w, summary->height());
	row->show();

	_collapsibleThoughts.append({
		row, summary, content, chevron, false
	});
	row->installEventFilter(this);
	updateMimicryThemeColors();
}

int Sidebar::finalizeStreamingThought() {
	if (!_streamingThoughtBubble || _streamingThoughtText.isEmpty()) {
		if (_streamingThoughtBubble) {
			const auto toDelete = _streamingThoughtBubble;
			const auto wasInExploration = _explorationActive
				&& _explorationInner
				&& toDelete->parentWidget() == _explorationInner.data();
			_streamingThoughtTimer.cancel();
			_streamingThoughtBubble = nullptr;
			_streamingThoughtLabel = nullptr;
			_streamingThoughtHeader = nullptr;
			_streamingThoughtChevron = nullptr;
			_streamingThoughtText.clear();
			toDelete->hide();
			toDelete->deleteLater();
			if (wasInExploration) {
				layoutExplorationContents();
				return _logHeight;
			}
			_logHeight = 0;
			for (auto *child : _logInner->children()) {
				if (child != toDelete) {
					if (auto *w = qobject_cast<QWidget*>(child)) {
						_logHeight = qMax(_logHeight, w->y() + w->height());
					}
				}
			}
			_logHeight += kMsgSpacing;
		}
		return _logHeight;
	}
	const auto elapsedSec = (QDateTime::currentMSecsSinceEpoch() - _thoughtBlockStartMs) / 1000.0;
	const auto secStr = QString::number(elapsedSec, 'f', 1);
	const auto thoughtEntry = secStr + u"|"_q + _streamingThoughtText;

	// Inside an exploration the streaming bubble belongs to the wrapper.
	// We flip the header to past-tense, force-collapse the body (so by
	// default the wrapper shows a compact list of "Thought for X.Xs"
	// rows), and register the bubble in `_finishedInnerThoughts` so
	// the click filter can still toggle it open after the streaming
	// QPointers are nulled. Persisted via _displayLog so chat reload
	// can rebuild the same structure; contextLog gets the body too so
	// the model sees what was thought.
	if (_explorationActive
		&& _explorationInner
		&& _streamingThoughtBubble->parentWidget() == _explorationInner.data()) {
		freezeStreamingThoughtHeader();

		// Snapshot the streaming pointers into a finished entry so it
		// stays clickable. wrapperBubble links the entry back to the
		// owning exploration so the toggle helper knows which inner
		// column to reflow.
		FinishedInnerThought ft;
		ft.bubble = _streamingThoughtBubble;
		ft.header = _streamingThoughtHeader;
		ft.content = _streamingThoughtLabel;
		ft.chevron = _streamingThoughtChevron;
		ft.wrapperBubble = _explorationBubble;
		ft.expanded = false;
		// The matching `thought` entry hasn't been pushed yet — the
		// `_displayLog.append` for it happens a few lines below.
		// We use the size-AFTER-append index, which equals the
		// current size (the next push slot).
		ft.displayLogIdx = _displayLog.size();
		_finishedInnerThoughts.push_back(ft);

		// Force-collapse the bubble before letting the streaming
		// pointers go. Per the user's spec: a streaming thought is
		// expanded by default; once it ends (end_of_thought OR a grep
		// starts after it) the body collapses. We keep the user's
		// per-thought expansion state through wrapper toggles via the
		// FinishedInnerThought entry — re-expanding is a click on the
		// bubble after this point.
		const int oldH = _streamingThoughtBubble->height();
		_streamingThoughtCollapsed = true;
		if (_streamingThoughtChevron) {
			_streamingThoughtChevron->setIconOverride(
				&st::mimicryThoughtChevronCollapsed,
				&st::mimicryThoughtChevronCollapsed);
		}
		layoutStreamingThoughtBubble();
		const int newH = _streamingThoughtBubble->height();
		const int delta = newH - oldH; // typically negative (shrink)

		_displayLog.append({ u"thought"_q, thoughtEntry });
		_contextLog.append({ u"thought"_q, thoughtEntry });
		_streamingThoughtBubble = nullptr;
		_streamingThoughtLabel = nullptr;
		_streamingThoughtHeader = nullptr;
		_streamingThoughtChevron = nullptr;
		_pendingThoughtContent = nullptr;
		_pendingThoughtText.clear();
		_streamingThoughtText.clear();
		// The collapsed bubble is shorter than the expanded one was.
		// The trailing inner-spacing reservation we set when adding
		// the bubble already accounted for the OLD height; subtract
		// the delta so the next inner widget doesn't sit in a phantom
		// gap left by the collapsed body.
		_explorationInnerHeight = qMax(0, _explorationInnerHeight + delta);
		layoutExplorationContents();
		saveCurrentChat();
		return _logHeight;
	}

	_streamingThoughtTimer.cancel();
	const auto toDelete = _streamingThoughtBubble;
	_streamingThoughtBubble = nullptr;
	_streamingThoughtLabel = nullptr;
	_streamingThoughtHeader = nullptr;
	_streamingThoughtChevron = nullptr;
	_pendingThoughtContent = nullptr;
	_pendingThoughtText.clear();
	_streamingThoughtText.clear();
	toDelete->hide();
	toDelete->deleteLater();

	// Reset the placement anchor to the pooled-content bottom BEFORE appending
	// the collapsed thought. The streaming bubble we just deleted left
	// `_logHeight` at its tall expanded bottom; appendToLog clamps the new pool
	// entry to `_logHeight + spacing`, which would strand the one-line collapsed
	// thought at the bottom of the now-empty expanded region — the giant gap.
	_logHeight = _totalLogHeight;
	appendToLog(u"thought"_q, thoughtEntry);
	saveCurrentChat();
	_logHeight = _totalLogHeight;
	return _logHeight;
}

int Sidebar::computeContentBottom() {
	QVector<QWidget*> widgets;
	for (auto *child : _logInner->children()) {
		auto *w = qobject_cast<QWidget*>(child);
		if (!w || w == _bottomSpacer) continue;
		if (!w->isVisible()) continue;
		widgets.append(w);
	}
	std::sort(widgets.begin(), widgets.end(), [](QWidget *a, QWidget *b) {
		if (a->y() != b->y()) return a->y() < b->y();
		return a->x() < b->x();
	});
	const int dynamicSpacing = qMax(4, int(width() * 0.022));
	auto y = dynamicSpacing;
	for (auto *w : widgets) {
		auto h = w->height();
		for (auto &ct : _collapsibleThoughts) {
			if (ct.row == w) {
				if (ct.expanded && ct.content && ct.summary) {
					h = ct.summary->height() + 2 + ct.content->height();
				} else if (ct.summary) {
					h = ct.summary->height();
				}
				break;
			}
		}
		y += h + dynamicSpacing;
	}
	return y;
}

void Sidebar::recountSpacer() {
	if (!_bottomSpacer) return;
	const auto viewport = _scroll->height();
	if (viewport <= 0) return;

	int realBottom = _totalLogHeight;

	if (_streamingThoughtBubble && _streamingThoughtBubble->isVisible()) {
		realBottom = qMax(realBottom, _streamingThoughtBubble->y() + _streamingThoughtBubble->height());
	}
	if (_streamingResponseBubble && _streamingResponseBubble->isVisible()) {
		realBottom = qMax(realBottom, _streamingResponseBubble->y() + _streamingResponseBubble->height());
	}
	if (_routingBubble && _routingBubble->isVisible()) {
		realBottom = qMax(realBottom, _routingBubble->y() + _routingBubble->height());
	}
	if (_draftingBubble && _draftingBubble->isVisible()) {
		realBottom = qMax(realBottom, _draftingBubble->y() + _draftingBubble->height());
	}
	if (_thinkingBubble && _thinkingBubble->isVisible()) {
		realBottom = qMax(realBottom, _thinkingBubble->y() + _thinkingBubble->height());
	}
	if (_explorationBubble && _explorationBubble->isVisible()) {
		realBottom = qMax(realBottom, _explorationBubble->y() + _explorationBubble->height());
	}
	int spacerH = 0;
	const auto lastUserIdx = lastUserEntryIndex();
	if (lastUserIdx >= 0 && lastUserIdx < _cumulativeY.size()) {
		const auto userY = _cumulativeY[lastUserIdx];
		const auto blockH = realBottom - userY;
		spacerH = viewport - blockH;
	} else {
		spacerH = viewport - realBottom;
	}

	spacerH = qMax(st::mimicryInputBarPadding * 2, spacerH);

	const auto spacerWidth = qMax(1, _logInner->width());
	_bottomSpacer->moveToLeft(0, realBottom);
	_bottomSpacer->resize(spacerWidth, spacerH);
	_logInner->resize(spacerWidth, realBottom + spacerH);
	_bottomSpacer->lower();

	// Per-turn outer frames track the visual layout, so refresh them
	// on every spacer recount — that's the catch-all called from
	// streaming events, exploration toggles, resize commits, etc.
	relayoutAiTurns();
}

int Sidebar::availableTextWidth() {
	return qMax(1, int((_logInner->width() - kPadding * 2) * kTextWidthFactor));
}

int Sidebar::userMessageWidth() {
	return qMax(1, _logInner->width() - kPadding * 2);
}

int Sidebar::contentLeftOffset() {
	return qMax(0, (_logInner->width() - availableTextWidth()) / 2);
}

void Sidebar::resizeAllLogContent() {
	const auto aiWidth = availableTextWidth();
	const auto userWidth = userMessageWidth();
	if (aiWidth <= 0 || userWidth <= 0) return;

	// Resize live streaming widgets (outside pool)
	if (_streamingThoughtBubble && _streamingThoughtLabel) {
		// Header + chevron + label are all driven by the layout helper
		// which measures the natural label height after wrapping.
		layoutStreamingThoughtBubble();
	}
	if (_explorationBubble) {
		layoutExplorationContents();
	}
	if (_streamingResponseBubble && _streamingResponseLabel) {
		_streamingResponseLabel->resizeToWidth(aiWidth);
		_streamingResponseBubble->resize(aiWidth, _streamingResponseLabel->height());
	}
	if (_thinkingBubble && _thinkingLabel) {
		_thinkingLabel->resizeToWidth(aiWidth);
		_thinkingBubble->resize(aiWidth, _thinkingLabel->height());
	}
	if (_pendingThoughtContent) {
		_pendingThoughtContent->resizeToWidth(aiWidth);
	}

}

void Sidebar::relayoutLog(bool scrollToBottom) {
	updatePool();
	if (scrollToBottom && !_streamingThoughtBubble && !_streamingResponseBubble) {
		_scroll->scrollToY(qMax(0, _totalLogHeight - _scroll->height()), _totalLogHeight);
	}
}

void Sidebar::scheduleScrollToBottom(bool forceScroll) {
	if (forceScroll) _forceScrollToBottom = true;
	if (_scrollToBottomScheduled) return;
	_scrollToBottomScheduled = true;
	base::call_delayed(0, this, [=] {
		const auto force = _forceScrollToBottom;
		_forceScrollToBottom = false;
		performScrollToBottom(force);
	});
}

void Sidebar::performScrollToBottom(bool forceScroll) {
	if (!_scrollToBottomScheduled) return;
	_scrollToBottomScheduled = false;
	relayoutLog();

	const int viewport = _scroll->height();
	const int scrollMax = qMax(0, _logInner->height() - viewport);

	if (!_userWasAtBottom && !forceScroll) return;

	if (_loading && _lastUserBubble && _lastUserBubble->isVisible()) {
		const int userTop = _lastUserBubble->y() - kPadding;
		int contentBottom = _totalLogHeight;
		if (_streamingResponseBubble && _streamingResponseBubble->isVisible()) {
			contentBottom = qMax(contentBottom, _streamingResponseBubble->y() + _streamingResponseBubble->height());
		}
		if (_streamingThoughtBubble && _streamingThoughtBubble->isVisible()) {
			contentBottom = qMax(contentBottom, _streamingThoughtBubble->y() + _streamingThoughtBubble->height());
		}
		if (contentBottom - userTop > viewport - kPadding * 2) {
			_scroll->scrollToY(qBound(0, contentBottom - viewport + kPadding * 2, scrollMax), -1);
		} else {
			_scroll->scrollToY(qBound(0, userTop, scrollMax), -1);
		}
	} else {
		_scroll->scrollToY(scrollMax, -1);
	}
}

void Sidebar::updateCardsPhysics() {
	updatePool();

	if (_headerOverlay) _headerOverlay->raise();
	_input->raise();
	_sendButton->raise();
	_modelLabel->raise();
	if (_modelArrow) _modelArrow->raise();
	if (_contextMeterLabel) _contextMeterLabel->raise();
	if (_contextRing) _contextRing->raise();
	if (_errorBanner) _errorBanner->raise();
	if (_panelVisible && _chatPanel) {
		// The chat-management panel overlays the whole sidebar; keep it on
		// top when the input row gets re-raised by a log clear/update —
		// otherwise the send button and input punch through it.
		_chatPanel->raise();
	}
}

void Sidebar::updateMimicryThemeColors() {
	const auto mutedFg = std::optional(st::windowSubTextFg->c);

	for (auto &s : _aiPool) {
		if (s.boundIndex < 0 || s.boundIndex >= _logEntries.size()) continue;
		const auto &role = _logEntries[s.boundIndex].role;
		if (role == u"thought"_q) {
			if (s.summary) s.summary->setTextColorOverride(mutedFg);
			if (s.content) s.content->setTextColorOverride(mutedFg);
		} else if (role == u"grep"_q || role == u"system"_q) {
			if (s.label) s.label->setTextColorOverride(mutedFg);
		}
	}
	if (_streamingThoughtLabel) {
		_streamingThoughtLabel->setTextColorOverride(mutedFg);
	}
	if (_streamingResponseLabel) {
		_streamingResponseLabel->setTextColorOverride(std::nullopt);
	}
	if (_thinkingLabel) {
		_thinkingLabel->setTextColorOverride(mutedFg);
	}
}

void Sidebar::removeThinkingBubble() {
	_thinkingTimer.cancel();
	_thinkingLabel = nullptr;
	if (_thinkingBubble) {
		_thinkingBubble->deleteLater();
		_thinkingBubble = nullptr;
		_logHeight = currentVisibleLogBottom();
		recountSpacer();
	}
}

bool Sidebar::nothingGeneratedSinceLastUser() const {
	// Walk back to the most recent user entry in the persistent log.
	int lastUserIdx = -1;
	for (int i = _displayLog.size(); i-- > 0;) {
		if (_displayLog[i].first == u"user"_q) {
			lastUserIdx = i;
			break;
		}
	}
	if (lastUserIdx < 0) return false;

	// Anything that was emitted *after* the last user entry counts as
	// "generated" — thoughts, exploration markers, greps, the
	// assistant's response, an action card. If the only thing past
	// the user entry is itself, we're still in the planning phase.
	for (int i = lastUserIdx + 1; i < _displayLog.size(); ++i) {
		const auto &role = _displayLog[i].first;
		if (role == u"thought"_q
			|| role == u"grep"_q
			|| role == u"assistant"_q
			|| role == u"exploration_start"_q
			|| role == u"exploration_end"_q
			|| role == u"action_pending"_q
			|| role == u"action_sent"_q
			|| role == u"action_declined"_q) {
			return false;
		}
	}

	// Live indicators that haven't promoted into _displayLog yet still
	// mean "the AI is doing something visible". We count any of them
	// as generated work so we don't yank the user message back out
	// from under them.
	if (_streamingThoughtBubble
		|| _streamingResponseBubble
		|| _explorationActive
		|| !_streamingThoughtText.isEmpty()
		|| !_streamingResponseText.isEmpty()) {
		return false;
	}
	return true;
}

void Sidebar::restoreLastUserMessageToInput() {
	// Closing the editor first prevents a stale `_editingCardSlotIndex`
	// outliving the entry it refers to (the restore wipes the last user
	// entry and would leave the editor anchored to a now-defunct slot).
	closeInlineEditor();

	int lastUserIdx = -1;
	for (int i = _displayLog.size(); i-- > 0;) {
		if (_displayLog[i].first == u"user"_q) {
			lastUserIdx = i;
			break;
		}
	}
	if (lastUserIdx < 0) return;

	const auto restoredText = _displayLog[lastUserIdx].second;

	// Drop the user entry and any system-only tail (placeholder
	// "thinking..." rows that sneaked in won't matter — they're
	// transient widgets, not log entries) from the persistent
	// displayLog.
	_displayLog.resize(lastUserIdx);

	// Remove the matching tail from contextLog. We match by both role
	// and text in case earlier entries happen to share a string.
	for (int i = _contextLog.size(); i-- > 0;) {
		if (_contextLog[i].first == u"user"_q
			&& _contextLog[i].second == restoredText) {
			_contextLog.resize(i);
			break;
		}
	}

	// Drop the corresponding entry from the pool model so the visible
	// card is unbound on the next updatePool. We walk forward from
	// the end and stop at the first matching user entry — log entries
	// are appended in order so this matches the same instance we
	// just removed from displayLog.
	for (int i = _logEntries.size(); i-- > 0;) {
		if (_logEntries[i].role == u"user"_q
			&& _logEntries[i].text == restoredText) {
			_logEntries.remove(i);
			break;
		}
	}

	// Restore the message into the input field, OVERWRITING any draft
	// the user typed in the meantime — that's the explicit spec: the
	// stop click is "give me back what I just sent". setTextWithTags
	// with the default `NewEntry` history action moves the caret to
	// the end of the inserted text, so subsequent typing appends.
	if (_input) {
		TextWithTags textWithTags;
		textWithTags.text = restoredText;
		_input->setTextWithTags(textWithTags);
		_input->setFocusFast();
	}

	// Suppress any in-flight stream events for the cancelled job so
	// they don't dirty the now-truncated log. The flag is cleared by
	// the next onSend (existing partial-cleanup path) or by clearLog.
	_lastGenerationAborted = true;

	// Recompute heights and rebind the pool so the visible user card
	// disappears, and persist the truncated log to disk.
	rebuildCumulativeY();
	_logHeight = _totalLogHeight;
	updatePool();
	relayoutLog();
	recountSpacer();
	saveCurrentChat();
}

void Sidebar::collapseOldJobs() {
	for (int i = _lastJobStartIdx; i < _contextLog.size(); ++i) {
		auto &entry = _contextLog[i];
		if (entry.first == u"thought"_q) {
			entry.second = u"[thought]"_q;
		} else if (entry.first == u"grep"_q) {
		} else if (entry.first == u"grep_result"_q) {
			_contextLog.remove(i);
			--i;
		}
	}
	_lastJobStartIdx = _contextLog.size();
}

// ═══════════════════ WIDGET POOL VIRTUALIZATION ═══════════════════

int Sidebar::lastUserEntryIndex() const {
	for (int i = _logEntries.size() - 1; i >= 0; --i) {
		if (_logEntries[i].role == u"user"_q) return i;
	}
	return -1;
}

bool Sidebar::isStreamingIntoEntry(int logEntryIndex) const {
	// While an answer is streaming, the live text lives in
	// `_streamingResponseBubble` and only becomes a `_logEntries`
	// entry of role "assistant" after `flushStreamingResponseToPool`.
	// So in 99% of cases an entry already in `_logEntries` is final.
	// The exception we still want to guard: between rounds of a
	// multi-step generation, we may briefly flush the latest
	// assistant text into the log AND keep `_loading` true (the
	// next round is being prepared). In that window the very last
	// assistant entry is "fresh" — we don't want to flash a hover
	// border on it before the round is fully done.
	if (!_loading) return false;
	if (logEntryIndex < 0 || logEntryIndex >= _logEntries.size()) {
		return false;
	}
	if (_logEntries[logEntryIndex].role != u"assistant"_q) return false;
	for (int i = _logEntries.size() - 1; i > logEntryIndex; --i) {
		if (_logEntries[i].role == u"user"_q) return false;
	}
	return true;
}

int Sidebar::measureEntryHeight(const QString &role, const QString &text, int w, bool expanded) {
	if (w <= 0) return 20;

	if (role == u"thought"_q) {
		if (!_measureThoughtSummary) return 20;
		auto thoughtText = text;
		auto summaryText = u"Thought"_q;
		const auto pipeIdx = text.indexOf(u'|');
		if (pipeIdx > 0 && pipeIdx < 8) {
			const auto secPart = text.left(pipeIdx);
			bool ok = false;
			secPart.toDouble(&ok);
			if (ok) {
				summaryText = u"Thought for "_q + secPart + u"s "_q;
				thoughtText = text.mid(pipeIdx + 1);
			}
		}
		_measureThoughtSummary->setText(summaryText);
		_measureThoughtSummary->resizeToWidth(qMax(1, w - 20));
		if (expanded && _measureThoughtContent) {
			_measureThoughtContent->setText(thoughtText);
			_measureThoughtContent->resizeToWidth(w);
			return _measureThoughtSummary->height() + 2 + _measureThoughtContent->height();
		}
		return _measureThoughtSummary->height();
	}

	if (role == u"user"_q) {
		if (!_measureLabelUser) return 40;
		// `_logEntries` rows can't be addressed by index from this
		// helper (it's text/role-driven, used by remeasure/append),
		// so the inline-editor override has to live at the call sites
		// (bindCardSlot / repositionCardSlot read
		// `_inlineEditorCachedHeight` directly when index ==
		// `_editingCardSlotIndex`). When the editor opens we patch
		// `_logEntries[index].cachedHeight` once and rebuildCumulativeY,
		// so subsequent layout passes pick up the inflated height
		// without going through this helper at all.
		const auto userW = qMax(1, (_logInner->width() - kPadding * 2));
		_measureLabelUser->setText(text);
		_measureLabelUser->resizeToWidth(qMax(1, userW - kMsgPadding * 4 - 40));
		const auto lineH = st::mimicryLogUser.style.font->height;
		const auto maxTextH = lineH * kUserCardMaxLines;
		const auto textH = qMin(_measureLabelUser->height(), maxTextH);
		return textH + kMsgPadding * 4;
	}

	if (role == u"assistant"_q) {
		if (!_measureLabelAssistant) return 20;
		_measureLabelAssistant->setText(text);
		_measureLabelAssistant->resizeToWidth(w);
		return _measureLabelAssistant->height();
	}

	if (role == u"action_pending"_q || role == u"action_sent"_q || role == u"action_declined"_q) {
		const auto collapsed = (role != u"action_pending"_q)
			|| actionAutoMode();
		const auto pad = st::mimicryActionPadding;
		const auto spacing = st::mimicryActionSpacing;
		const auto cardW = qMax(1, (_logInner->width() - kPadding * 2));
		const auto contentW = qMax(1, cardW - pad * 2);
		const auto tabIdx = text.indexOf(u'\t');
		const auto displayName = (tabIdx >= 0) ? text.left(tabIdx) : text;
		const auto messageText = (tabIdx >= 0) ? text.mid(tabIdx + 1) : QString();
		if (!_measureThoughtSummary || !_measureLabelAssistant) return 60;
		_measureThoughtSummary->setText(u"To: "_q + displayName);
		_measureThoughtSummary->resizeToWidth(contentW);
		int h = pad + _measureThoughtSummary->height() + spacing;
		_measureLabelAssistant->setText(messageText);
		_measureLabelAssistant->resizeToWidth(contentW);
		if (collapsed) {
			const auto lineH = st::mimicryLogAssistant.style.font->height;
			const auto maxH = lineH * kActionCollapsedMaxLines;
			h += qMin(_measureLabelAssistant->height(), maxH) + spacing + 2;
		} else {
			h += _measureLabelAssistant->height() + spacing + 2;
		}
		h += st::mimicryActionButtonHeight + pad;
		return h;
	}

	// system, grep
	if (!_measureLabelSystem) return 20;
	_measureLabelSystem->setText(text);
	_measureLabelSystem->resizeToWidth(w);
	return _measureLabelSystem->height();
}

void Sidebar::rebuildCumulativeY() {
	const int spacing = qMax(4, int(width() * 0.022));
	// Each turn's hover footer ("Responded in X.Xs" + the 3-dot menu)
	// is anchored to the bottom of the per-turn frame. Reserve a band
	// of empty space after the last entry of every turn so the footer
	// sits below the response instead of painting over its final line.
	const auto footerReserve = qMax(
		st::mimicryBubbleThreeDots.height,
		st::mimicryLogSystem.style.font->height) + kMsgSpacing;
	_cumulativeY.resize(_logEntries.size());
	int y = spacing;

	// Pool entries are not the only things in `_logInner`. Each
	// finished exploration wrapper sits between two pool entries
	// (typically the user message and the assistant response that
	// followed it) and consumes vertical space that the old version
	// of this function ignored — leading to assistant pool entries
	// being placed at the same Y as the wrapper after every
	// resize-commit / thought-toggle. We walk `_displayLog` instead
	// of `_logEntries` so we see the exploration_start / _end markers
	// that mark wrapper boundaries, and we reposition each wrapper's
	// bubble to the cumulative cursor as we go.
	int poolIdx = 0;
	int wrapperIdx = 0;
	bool insideWrapper = false;
	for (int i = 0; i < _displayLog.size(); ++i) {
		const auto &role = _displayLog[i].first;
		if (role == u"exploration_start"_q) {
			insideWrapper = true;
			Ui::RpWidget *wrapperBubble = nullptr;
			if (wrapperIdx < int(_finishedExplorations.size())) {
				auto &fx = _finishedExplorations[wrapperIdx];
				if (fx.bubble) {
					// Re-layout the wrapper at the current available
					// width so its bubble height is accurate before
					// we read it (header text may have re-wrapped on
					// resize). layoutFinishedExploration is safe to
					// call mid-rebuild — it only touches its own
					// child widgets and the spacer.
					layoutFinishedExploration(fx);
					wrapperBubble = fx.bubble;
				}
				++wrapperIdx;
			} else if (_explorationActive && _explorationBubble) {
				// No matching finished entry yet — this marker is for
				// the live wrapper currently streaming. Its size is
				// owned by the streaming handlers; we just reposition.
				wrapperBubble = _explorationBubble;
			}
			if (wrapperBubble) {
				wrapperBubble->move(wrapperBubble->x(), y);
				y += wrapperBubble->height() + spacing;
			}
			continue;
		}
		if (role == u"exploration_end"_q) {
			insideWrapper = false;
			continue;
		}
		// Inner thought / grep entries belong to the current
		// wrapper's inner column, not the pool — their visual space
		// is already counted in fx.bubble->height() above.
		if (insideWrapper && (role == u"thought"_q || role == u"grep"_q)) {
			continue;
		}
		// Anything else is a pool entry. Match it to the next slot
		// in `_logEntries` (which mirrors `_displayLog`'s pool-entry
		// subsequence in the same order) and advance the cursor by
		// its cached height + spacing. User messages get the wider
		// `kUserToAiSpacing` post-gap so the AI content below sits
		// inside a visibly broader band the per-turn outer frame
		// can paint over.
		if (poolIdx < _logEntries.size()) {
			_cumulativeY[poolIdx] = y;
			const auto thisRole = _logEntries[poolIdx].role;
			auto post = (thisRole == u"user"_q)
				? kUserToAiSpacing
				: spacing;
			const auto endsTurn = (thisRole != u"user"_q)
				&& (poolIdx + 1 >= _logEntries.size()
					|| _logEntries[poolIdx + 1].role == u"user"_q);
			// Don't reserve footer space under the very last entry while a turn
			// is still streaming (_loading): the footer (time + 3-dot menu) only
			// appears once the turn finishes, so reserving it mid-stream wedges a
			// gap between the last pooled entry and the content streaming below.
			const bool lastWhileStreaming =
				(poolIdx + 1 >= _logEntries.size()) && _loading;
			if (endsTurn && !lastWhileStreaming) {
				post += footerReserve;
			}
			y += _logEntries[poolIdx].cachedHeight + post;
			++poolIdx;
		}
	}
	// Any pool entries we couldn't pair up with a `_displayLog`
	// entry (shouldn't happen in practice, but defensively) get a
	// fall-through layout at the end so they don't all collapse to
	// y=0 and overlap each other.
	while (poolIdx < _logEntries.size()) {
		_cumulativeY[poolIdx] = y;
		const auto thisRole = _logEntries[poolIdx].role;
		auto post = (thisRole == u"user"_q)
			? kUserToAiSpacing
			: spacing;
		const auto endsTurn = (thisRole != u"user"_q)
			&& (poolIdx + 1 >= _logEntries.size()
				|| _logEntries[poolIdx + 1].role == u"user"_q);
		const bool lastWhileStreaming =
			(poolIdx + 1 >= _logEntries.size()) && _loading;
		if (endsTurn && !lastWhileStreaming) {
			post += footerReserve;
		}
		y += _logEntries[poolIdx].cachedHeight + post;
		++poolIdx;
	}
	_totalLogHeight = y;
}

int Sidebar::findFirstVisible(int scrollTop) {
	if (_cumulativeY.isEmpty()) return 0;
	const auto it = std::lower_bound(
		_cumulativeY.begin(), _cumulativeY.end(), scrollTop);
	auto idx = static_cast<int>(it - _cumulativeY.begin());
	return qMax(0, idx - 1);
}

PoolSlot Sidebar::createPoolSlot() {
	PoolSlot s;
	s.bubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
	s.bubble->installEventFilter(this);
	s.bubble->hide();

	const auto isAction = std::make_shared<bool>(false);
	const auto isHovered = std::make_shared<bool>(false);
	const auto isAssistant = std::make_shared<bool>(false);
	s.bubble->paintRequest() | rpl::on_next(
		[b = s.bubble, isAction, isHovered, isAssistant](QRect) {
			Painter p(b);
			p.setRenderHint(QPainter::Antialiasing);
			if (*isAction) {
				p.setPen(Qt::NoPen);
				p.setBrush(st::historyComposeAreaBg);
				const auto r = st::mimicryActionRadius;
				p.drawRoundedRect(b->rect(), r, r);
				auto border = st::windowFg->c;
				border.setAlphaF(0.18);
				p.setPen(QPen(border, 1.5));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(
					QRectF(b->rect()).adjusted(0.75, 0.75, -0.75, -0.75),
					r,
					r);
				return;
			}
			// Hover-only thin border on individual assistant bubbles
			// was retired in favour of the per-turn outer frame
			// (`_turnFrames`) which wraps every AI-produced widget for
			// a turn at once. The hover-state plumbing for the 3-dot
			// menu lives below and still uses `*isHovered` — we just
			// no longer draw a border here.
			(void)isAssistant;
			(void)isHovered;
		}, s.bubble->lifetime());
	s._isActionFlag = isAction;
	s._isHoveredFlag = isHovered;
	s._isAssistantFlag = isAssistant;

	// Pool slot labels are reused across many entries (assistant
	// body, grep status, system message, thought summary/content).
	// All body labels are selectable so the user can drag-pick text;
	// the thought-summary header gets PointingHand + click-to-toggle
	// when the slot is bound to a thought entry. Cursor on the bubble
	// itself stays Arrow (it's just a layout container).
	//
	// We also install our own eventFilter so a press starting on a
	// body label feeds into the sidebar drag-select state machine.
	// Returning false from the filter on body events keeps FlatLabel's
	// own intra-label text selection working alongside the
	// cross-widget drag.
	s.label = Ui::CreateChild<Ui::FlatLabel>(s.bubble, QString(), st::mimicryLogAssistant);
	s.label->setSelectable(true);
	s.label->installEventFilter(this);
	s.label->moveToLeft(0, 0);
	s.label->show();

	s.summary = Ui::CreateChild<Ui::FlatLabel>(s.bubble, QString(), st::mimicryLogThought);
	// Cursor is set per-bind in `repositionAiSlot` because the summary
	// label doubles as a thought header (clickable, PointingHand) and
	// as the "To: <name>" line on action_pending cards (informational,
	// Arrow). The eventFilter is installed once and gates by role.
	s.summary->installEventFilter(this);
	s.summary->moveToLeft(0, 0);
	s.summary->hide();

	s.chevron = Ui::CreateChild<Ui::IconButton>(s.bubble, st::mimicryThoughtChevron);
	s.chevron->setIconOverride(&st::mimicryThoughtChevronCollapsed, &st::mimicryThoughtChevronCollapsed);
	s.chevron->installEventFilter(this);
	s.chevron->hide();

	s.content = Ui::CreateChild<Ui::FlatLabel>(s.bubble, QString(), st::mimicryLogThought);
	s.content->setSelectable(true);
	s.content->installEventFilter(this);
	s.content->hide();

	return s;
}

CardSlot Sidebar::createCardSlot() {
	CardSlot s;
	s.isTruncated = std::make_shared<bool>(false);
	s.anchor = Ui::CreateChild<Ui::RpWidget>(_logInner);
	s.anchor->setAttribute(Qt::WA_TransparentForMouseEvents, true);
	s.anchor->paintRequest() | rpl::on_next([](QRect) {}, s.anchor->lifetime());
	s.anchor->hide();

	s.card = Ui::CreateChild<CardWidget>(this, _scroll->viewport());
	const auto trunc = s.isTruncated;
	s.card->paintRequest() | rpl::on_next([w = s.card, trunc](QRect) {
		Painter p(w);
		if (!p.isActive()) return;
		p.setRenderHint(QPainter::Antialiasing);
		p.setBrush(st::historyComposeAreaBg);
		auto border = st::windowFg->c;
		border.setAlphaF(0.18);
		const auto bw = kUserCardBorderWidth;
		p.setPen(QPen(border, bw));
		const auto half = bw / 2.0;
		p.drawRoundedRect(
			QRectF(w->rect()).adjusted(half, half, -half, -half),
			st::mimicryInputBarRadius,
			st::mimicryInputBarRadius);
		if (*trunc) {
			const auto fadeH = st::mimicryLogUser.style.font->height;
			const auto fadeTop = w->height() - kMsgPadding * 2 - fadeH;
			auto fadeRect = QRect(kMsgPadding * 2, fadeTop, w->width() - kMsgPadding * 4, fadeH + kMsgPadding * 2);
			auto grad = QLinearGradient(fadeRect.topLeft(), fadeRect.bottomLeft());
			auto bg = st::historyComposeAreaBg->c;
			bg.setAlphaF(0.0);
			grad.setColorAt(0.0, bg);
			bg.setAlphaF(1.0);
			grad.setColorAt(1.0, bg);
			p.setPen(Qt::NoPen);
			p.setBrush(grad);
			p.drawRect(fadeRect);
		}
	}, s.card->lifetime());

	// User card body. `setSelectable(true)` is required so the
	// cross-label drag-select controller can use this label as an
	// anchor / current endpoint and so character-level highlight
	// renders over the user message text. The card-level click-vs-
	// drag filter (eventFilter, the "Step 7" block) ensures that:
	//   • a press lands on the label, gets consumed by our card
	//     filter (`return true` for `isLabelTarget`) before
	//     FlatLabel's internal selection machinery can swallow it,
	//   • our cross-label state machine arms in parallel,
	//   • on a clean release without drag, the card filter opens
	//     the inline editor by hand (the card's `clicks()` signal
	//     would otherwise never fire because Qt routes the press
	//     to the topmost child — the label).
	s.label = Ui::CreateChild<Ui::FlatLabel>(s.card, QString(), st::mimicryLogUser);
	s.label->setSelectable(true);
	s.label->setAttribute(Qt::WA_TransparentForMouseEvents, false);
	s.label->installEventFilter(this);
	s.label->moveToLeft(kMsgPadding * 2, kMsgPadding * 2);
	s.label->show();
	s.card->hide();

	// Click on the card body opens the inline editor over this slot.
	// The slot's `boundIndex` may shift across rebinds, so we look up
	// the currently-bound slot by the card pointer at click time
	// instead of capturing it. The eventFilter writes `_pressWasDrag`
	// when the cursor moves beyond `QApplication::startDragDistance()`
	// between press and release, in which case we skip the editor —
	// the user was starting a selection, not requesting an edit.
	const auto cardPtr = s.card;
	s.card->clicks() | rpl::on_next([this, cardPtr](Qt::MouseButton) {
		for (auto &slot : _cardPool) {
			if (slot.card == cardPtr && slot.boundIndex >= 0) {
				if (slot._pressWasDrag) {
					slot._pressWasDrag = false;
					return;
				}
				openInlineEditor(slot.boundIndex);
				return;
			}
		}
	}, s.card->lifetime());

	// Hover-only "start over from this message" arrow. Lazily
	// hidden until the cursor enters the card; eventFilter on the
	// card forwards Enter/Leave to toggle visibility.
	s.startOverBtn = Ui::CreateChild<Ui::IconButton>(
		s.card,
		st::mimicryThoughtChevron);
	s.startOverBtn->setObjectName(u"mimicryStartOverBtn"_q);
	s.startOverBtn->setIconOverride(
		&st::mimicryThoughtChevronCollapsed,
		&st::mimicryThoughtChevronCollapsed);
	s.startOverBtn->hide();
	s.startOverBtn->setClickedCallback([this, cardPtr] {
		for (auto &slot : _cardPool) {
			if (slot.card == cardPtr && slot.boundIndex >= 0) {
				confirmAndStartOver(slot.boundIndex);
				return;
			}
		}
	});

	s.cardStopBtn = Ui::CreateChild<Ui::IconButton>(
		s.card,
		st::mimicryStopIcon);
	s.cardStopBtn->setObjectName(u"cardStopBtn"_q);
	s.cardStopBtn->hide();
	s.cardStopBtn->setClickedCallback([this] {
		if (findActionPendingIndex() >= 0) {
			base::call_delayed(0, this, [this] {
				declinePendingAction();
			});
		} else if (_foregroundIsMirror) {
			unlinkForegroundMirror();
			closeActiveExplorationOnError();
			if (_streamingThoughtBubble) {
				_logHeight = finalizeStreamingThought()
					+ kMsgSpacing;
			}
			flushStreamingResponseToPool();
			_streamingThoughtTimer.cancel();
			_grepDotsTimer.cancel();
			_activeGreps.clear();
			_loading = false;
			toggleStopMode(false);
			saveCurrentChat();
		} else if (!_streamRequestId.isEmpty()) {
			const auto nothingYet = nothingGeneratedSinceLastUser();
			if (nothingYet && _lastSendWasResend) {
				removeThinkingBubble();
				removeRoutingIndicator();
				_lastGenerationAborted = true;
			} else if (nothingYet) {
				restoreLastUserMessageToInput();
			}
			Mimicry::Rpc::CancelStreaming(_streamRequestId);
			_streamRequestId.clear();
			if (nothingYet) {
				_loading = false;
				toggleStopMode(false);
				if (_lastSendWasResend) saveCurrentChat();
			}
		}
	});

	s.card->installEventFilter(this);
	return s;
}

void Sidebar::ensurePoolCapacity(int aiNeeded, int cardNeeded) {
	while (static_cast<int>(_aiPool.size()) < aiNeeded) {
		_aiPool.push_back(createPoolSlot());
	}
	while (static_cast<int>(_cardPool.size()) < cardNeeded) {
		_cardPool.push_back(createCardSlot());
	}
}

void Sidebar::bindAiSlot(PoolSlot &slot, int index) {
	if (index < 0 || index >= _logEntries.size()) return;
	const auto &entry = _logEntries[index];
	const auto w = availableTextWidth();
	const auto x = contentLeftOffset();
	const auto y = (index < _cumulativeY.size()) ? _cumulativeY[index] : 0;

	slot.boundIndex = index;

	if (slot._isActionFlag) *slot._isActionFlag = false;

	if (entry.role == u"thought"_q) {
		auto thoughtText = entry.text;
		auto summaryText = u"Thought"_q;
		const auto pipeIdx = entry.text.indexOf(u'|');
		if (pipeIdx > 0 && pipeIdx < 8) {
			const auto secPart = entry.text.left(pipeIdx);
			bool ok = false;
			secPart.toDouble(&ok);
			if (ok) {
				summaryText = u"Thought for "_q + secPart + u"s "_q;
				thoughtText = entry.text.mid(pipeIdx + 1);
			}
		}
		slot.label->hide();
		slot.summary->setText(summaryText);
		slot.summary->resizeToWidth(qMax(1, w - 20));
		slot.summary->moveToLeft(0, 0);
		// Thought header strip is the click target — header label and
		// chevron use PointingHand to advertise that. Reset both to
		// PointingHand on every re-bind because action_pending may
		// have just changed them to Arrow on this same slot.
		slot.summary->setCursor(Qt::PointingHandCursor);
		slot.summary->show();

		slot.chevron->setIconOverride(
			entry.expanded ? &st::mimicryThoughtChevronExpanded : &st::mimicryThoughtChevronCollapsed,
			entry.expanded ? &st::mimicryThoughtChevronExpanded : &st::mimicryThoughtChevronCollapsed);
		slot.chevron->moveToLeft(
			slot.summary->naturalWidth() + 4,
			(slot.summary->height() - slot.chevron->height()) / 2 + 1);
		slot.chevron->setCursor(Qt::PointingHandCursor);
		slot.chevron->show();

		slot.content->setText(thoughtText);
		slot.content->resizeToWidth(w);
		slot.content->moveToLeft(0, slot.summary->height() + 2);

		int slotH;
		if (entry.expanded) {
			slot.content->show();
			slotH = slot.summary->height() + 2 + slot.content->height();
		} else {
			slot.content->hide();
			slotH = slot.summary->height();
		}
		slot.bubble->resize(w, slotH);
		// Bubble cursor stays Arrow — only the summary header and
		// chevron are clickable (per the cursor-strip model).
		slot.bubble->setCursor(Qt::ArrowCursor);
		slot.bubble->move(x, y);
		slot.bubble->show();

		const auto mutedFg = std::optional(st::windowSubTextFg->c);
		slot.summary->setTextColorOverride(mutedFg);
		slot.content->setTextColorOverride(mutedFg);
	} else if (entry.role == u"action_pending"_q
		|| entry.role == u"action_sent"_q
		|| entry.role == u"action_declined"_q) {
		if (slot._isActionFlag) *slot._isActionFlag = true;
		slot.chevron->hide();

		if (!slot.modeLabel) {
			slot.modeLabel = Ui::CreateChild<Ui::FlatLabel>(
				slot.bubble, QString(), st::mimicryActionModeLabel);
			slot.modeLabel->setObjectName(u"mimicryModeLabel"_q);
			slot.modeLabel->setCursor(style::cur_pointer);
			slot.modeLabel->setAttribute(Qt::WA_TransparentForMouseEvents, false);
			slot.modeLabel->installEventFilter(this);
		}
		if (!slot.modeArrow) {
			slot.modeArrow = Ui::CreateChild<Ui::IconButton>(
				slot.bubble, st::mimicryActionModeArrow);
			slot.modeArrow->setObjectName(u"mimicryModeArrow"_q);
			slot.modeArrow->setCursor(style::cur_pointer);
			slot.modeArrow->installEventFilter(this);
		}
		enum class ActionBtnKind { Accept, Decline };
		auto makeActionButton = [](QWidget *parent, const QString &text,
				ActionBtnKind kind, Fn<void()> clicked) {
			auto *btn = Ui::CreateChild<Ui::RpWidget>(parent);
			btn->setObjectName(u"mimicryActionBtn"_q);
			btn->setCursor(style::cur_pointer);
			const auto font = st::semiboldFont;
			const auto padH = 16;
			const auto w = font->width(text) + padH * 2;
			const auto h = st::mimicryActionButtonHeight;
			btn->resize(w, h);
			btn->paintRequest() | rpl::on_next([=](QRect) {
				const auto dark = Window::Theme::IsNightMode();
				QColor fill, border, fg;
				if (kind == ActionBtnKind::Accept) {
					fill = dark ? QColor(35, 75, 95) : QColor(255, 255, 255);
					border = dark ? QColor(255, 255, 255, 140) : QColor(0, 0, 0, 180);
					fg = dark ? QColor(200, 230, 245) : QColor(0, 0, 0);
				} else {
					fill = dark ? QColor(30, 45, 55) : QColor(230, 230, 230);
					border = dark ? QColor(255, 255, 255, 140) : QColor(0, 0, 0, 180);
					fg = dark ? QColor(200, 215, 225) : QColor(0, 0, 0);
				}
				Painter p(btn);
				p.setRenderHint(QPainter::Antialiasing);
				const auto pw = 1.5;
				p.setPen(QPen(border, pw));
				p.setBrush(fill);
				p.drawRoundedRect(QRectF(pw / 2, pw / 2, w - pw, h - pw), 5, 5);
				p.setPen(fg);
				p.setFont(font);
				p.drawText(btn->rect(), Qt::AlignCenter, text);
			}, btn->lifetime());
			btn->setAttribute(Qt::WA_TransparentForMouseEvents, false);
			struct ClickFilter : QObject {
				Fn<void()> cb;
				bool eventFilter(QObject *, QEvent *e) override {
					if (e->type() == QEvent::MouseButtonRelease) {
						cb();
						return true;
					}
					return false;
				}
			};
			auto *filter = new ClickFilter();
			filter->cb = clicked;
			filter->setParent(btn);
			btn->installEventFilter(filter);
			return btn;
		};
		if (!slot.acceptBtn) {
			slot.acceptBtn = makeActionButton(
				slot.bubble, u"accept"_q, ActionBtnKind::Accept,
				[this] { base::call_delayed(0, this, [this] { executePendingAction(); }); });
		}
		if (!slot.declineBtn) {
			slot.declineBtn = makeActionButton(
				slot.bubble, u"decline"_q, ActionBtnKind::Decline,
				[this] { base::call_delayed(0, this, [this] { declinePendingAction(); }); });
		}

		layoutActionCard(slot, index);
	} else {
		slot.summary->hide();
		slot.chevron->hide();
		slot.content->hide();
		slot.bubble->setCursor(Qt::ArrowCursor);

		slot.label->setText(entry.text);
		slot.label->resizeToWidth(w);
		slot.label->moveToLeft(0, 0);
		slot.label->show();

		const auto isGrepOrSystem = (entry.role == u"grep"_q
			|| entry.role == u"system"_q);
		if (isGrepOrSystem) {
			slot.label->setTextColorOverride(st::windowSubTextFg->c);
		} else {
			slot.label->setTextColorOverride(std::nullopt);
		}

		slot.bubble->resize(w, slot.label->height());
		slot.bubble->move(x, y);
		slot.bubble->show();

		const bool isAssistant = (entry.role == u"assistant"_q);
		if (slot._isAssistantFlag) *slot._isAssistantFlag = isAssistant;
		if (slot._isHoveredFlag) *slot._isHoveredFlag = false;

		// The per-slot 3-dot button is no longer used; the per-turn
		// frame's footer hosts a single Fork/Copy menu for the
		// whole turn. Keep any pre-existing button hidden so a
		// chat-reload that re-binds an old slot doesn't surface a
		// stale corner button.
		if (slot.threeDotBtn) {
			slot.threeDotBtn->hide();
		}
	}
}

void Sidebar::layoutActionCard(PoolSlot &slot, int index) {
	if (index < 0 || index >= _logEntries.size()) return;
	const auto &entry = _logEntries[index];
	const auto pad = st::mimicryActionPadding;
	const auto spacing = st::mimicryActionSpacing;
	const auto cardW = userMessageWidth();
	const auto contentW = qMax(1, cardW - pad * 2);
	const auto y = (index < _cumulativeY.size()) ? _cumulativeY[index] : 0;

	const auto tabIdx = entry.text.indexOf(u'\t');
	const auto displayName = (tabIdx >= 0) ? entry.text.left(tabIdx) : entry.text;
	const auto messageText = (tabIdx >= 0) ? entry.text.mid(tabIdx + 1) : QString();

	const auto collapsed = (entry.role != u"action_pending"_q)
		|| actionAutoMode();

	slot.summary->setTextColorOverride(std::nullopt);
	slot.summary->setText(u"To: "_q + displayName);
	slot.summary->resizeToWidth(contentW);
	slot.summary->moveToLeft(pad, pad);
	// Action card "To: <name>" is informational, not a header strip,
	// so reset cursor to Arrow (the same slot may have been bound to
	// a thought entry just before this binding switched it to Action).
	slot.summary->setCursor(Qt::ArrowCursor);
	slot.summary->show();

	slot.label->setTextColorOverride(std::nullopt);
	slot.label->setText(messageText);
	slot.label->resizeToWidth(contentW);
	slot.label->moveToLeft(pad, pad + slot.summary->height() + spacing);
	slot.label->show();

	int rowTop;
	if (collapsed) {
		const auto lineH = st::mimicryLogAssistant.style.font->height;
		const auto maxH = lineH * kActionCollapsedMaxLines;
		const auto clampedH = qMin(slot.label->height(), maxH);
		slot.label->resize(contentW, clampedH);
		rowTop = slot.label->y() + clampedH + spacing + 2;
	} else {
		rowTop = slot.label->y() + slot.label->height() + spacing + 2;
	}

	const auto btnH = st::mimicryActionButtonHeight;
	const auto vcenter = [&](int itemH) { return rowTop + (btnH - itemH) / 2; };

	slot.modeLabel->setText(actionAutoMode() ? u"Auto"_q : u"Manual"_q);
	slot.modeLabel->moveToLeft(pad, vcenter(slot.modeLabel->height()));
	slot.modeLabel->show();

	slot.modeArrow->moveToLeft(pad + slot.modeLabel->width() + 2, vcenter(slot.modeArrow->height()));
	slot.modeArrow->show();

	if (!collapsed) {
		slot.content->hide();
		slot.acceptBtn->show();
		slot.declineBtn->show();
		slot.declineBtn->moveToRight(pad, vcenter(slot.declineBtn->height()), cardW);
		slot.acceptBtn->moveToRight(
			pad + slot.declineBtn->width() + spacing,
			vcenter(slot.acceptBtn->height()), cardW);
	} else {
		slot.acceptBtn->hide();
		slot.declineBtn->hide();
		const auto statusText = (entry.role == u"action_sent"_q)
			? u"\u2713 sent"_q
			: (entry.role == u"action_declined"_q)
			? u"\u2715 declined"_q
			: u"\u2713 auto"_q;
		slot.content->setTextColorOverride(std::optional(st::windowSubTextFg->c));
		slot.content->setText(statusText);
		slot.content->resizeToNaturalWidth(contentW);
		slot.content->moveToRight(pad, vcenter(slot.content->height()), cardW);
		slot.content->show();
	}

	const auto slotH = rowTop + btnH + pad;
	slot.bubble->resize(cardW, slotH);
	slot.bubble->setCursor(Qt::ArrowCursor);
	slot.bubble->move(kPadding, y);
	slot.bubble->show();
}

void Sidebar::repositionAiSlot(PoolSlot &slot, int index) {
	if (index < 0 || index >= _logEntries.size()) return;
	const auto &entry = _logEntries[index];
	const auto w = availableTextWidth();
	const auto x = contentLeftOffset();
	const auto y = (index < _cumulativeY.size()) ? _cumulativeY[index] : 0;

	if (entry.role == u"thought"_q) {
		slot.summary->resizeToWidth(qMax(1, w - 20));
		slot.content->resizeToWidth(w);
		slot.chevron->setIconOverride(
			entry.expanded ? &st::mimicryThoughtChevronExpanded : &st::mimicryThoughtChevronCollapsed,
			entry.expanded ? &st::mimicryThoughtChevronExpanded : &st::mimicryThoughtChevronCollapsed);
		slot.chevron->moveToLeft(
			slot.summary->naturalWidth() + 4,
			(slot.summary->height() - slot.chevron->height()) / 2 + 1);
		int slotH;
		if (entry.expanded) {
			slot.content->show();
			slotH = slot.summary->height() + 2 + slot.content->height();
		} else {
			slot.content->hide();
			slotH = slot.summary->height();
		}
		slot.bubble->resize(w, slotH);
		slot.bubble->move(x, y);
	} else if (entry.role == u"action_pending"_q
		|| entry.role == u"action_sent"_q
		|| entry.role == u"action_declined"_q) {
		layoutActionCard(slot, index);
	} else {
		slot.label->resizeToWidth(w);
		slot.bubble->resize(w, slot.label->height());
		slot.bubble->move(x, y);
	}
}

void Sidebar::unbindAiSlot(PoolSlot &slot) {
	slot.boundIndex = -1;
	if (slot._isActionFlag) *slot._isActionFlag = false;
	if (slot._isAssistantFlag) *slot._isAssistantFlag = false;
	if (slot._isHoveredFlag) *slot._isHoveredFlag = false;
	if (slot.threeDotBtn) slot.threeDotBtn->hide();
	if (slot.bubble) {
		for (auto *child : slot.bubble->children()) {
			if (auto *w = qobject_cast<QWidget*>(child)) {
				if (w != slot.label && w != slot.summary
					&& w != slot.chevron && w != slot.content
					&& w != slot.modeLabel && w != slot.modeArrow
					&& w != slot.acceptBtn && w != slot.declineBtn
					&& w != slot.threeDotBtn) {
					w->deleteLater();
				}
			}
		}
		if (slot.modeLabel) slot.modeLabel->hide();
		if (slot.modeArrow) slot.modeArrow->hide();
		if (slot.acceptBtn) slot.acceptBtn->hide();
		if (slot.declineBtn) slot.declineBtn->hide();
		slot.bubble->hide();
	}
}

void Sidebar::bindCardSlot(CardSlot &slot, int index) {
	if (index < 0 || index >= _logEntries.size()) return;
	const auto &entry = _logEntries[index];
	const auto userW = userMessageWidth();
	const auto y = (index < _cumulativeY.size()) ? _cumulativeY[index] : 0;

	slot.boundIndex = index;

	slot.label->setText(entry.text);
	slot.label->resizeToWidth(qMax(1, userW - kMsgPadding * 4 - 40));
	slot.label->moveToLeft(kMsgPadding * 2, kMsgPadding * 2);
	slot.label->show();

	const auto lineH = st::mimicryLogUser.style.font->height;
	const auto maxTextH = lineH * kUserCardMaxLines;
	*slot.isTruncated = slot.label->height() > maxTextH;
	const auto textH = *slot.isTruncated ? maxTextH : slot.label->height();
	// When the inline editor owns this slot, the underlying card +
	// anchor must size to the editor's footprint so cards below it
	// are pushed down by the editor's full height. Without this, a
	// 12-row editor would overlap the next card.
	const auto cardHeight = (index == _editingCardSlotIndex
			&& _inlineEditorCachedHeight > 0)
		? _inlineEditorCachedHeight
		: (textH + kMsgPadding * 4);

	slot.anchor->resize(userW, cardHeight);
	slot.anchor->moveToLeft(kPadding, y);
	slot.anchor->show();

	slot.card->resize(userW, cardHeight);
	if (index == _editingCardSlotIndex) {
		// Editor sits over the card; hide the card body so neither
		// the painted border nor the text bleeds through.
		slot.card->hide();
	} else {
		slot.card->show();
	}

	if (slot.startOverBtn) {
		const auto sz = slot.startOverBtn->width();
		slot.startOverBtn->moveToRight(
			kMsgPadding,
			(slot.card->height() - sz) / 2,
			slot.card->width());
		slot.startOverBtn->hide();
	}
	updateCardStopButton(slot);
}

void Sidebar::repositionCardSlot(CardSlot &slot, int index) {
	if (index < 0 || index >= _logEntries.size()) return;
	const auto userW = userMessageWidth();
	const auto y = (index < _cumulativeY.size()) ? _cumulativeY[index] : 0;

	slot.label->resizeToWidth(qMax(1, userW - kMsgPadding * 4 - 40));
	const auto lineH = st::mimicryLogUser.style.font->height;
	const auto maxTextH = lineH * kUserCardMaxLines;
	*slot.isTruncated = slot.label->height() > maxTextH;
	const auto textH = *slot.isTruncated ? maxTextH : slot.label->height();
	const auto cardH = (index == _editingCardSlotIndex
			&& _inlineEditorCachedHeight > 0)
		? _inlineEditorCachedHeight
		: (textH + kMsgPadding * 4);

	if (slot.anchor) {
		slot.anchor->resize(userW, cardH);
		slot.anchor->moveToLeft(kPadding, y);
	}
	if (slot.card) {
		slot.card->resize(userW, cardH);
		if (index == _editingCardSlotIndex) {
			slot.card->hide();
		} else {
			slot.card->show();
		}
		if (slot.startOverBtn) {
			const auto sz = slot.startOverBtn->width();
			slot.startOverBtn->moveToRight(
				kMsgPadding,
				(slot.card->height() - sz) / 2,
				slot.card->width());
		}
	}
	updateCardStopButton(slot);
}

void Sidebar::unbindCardSlot(CardSlot &slot) {
	slot.boundIndex = -1;
	if (slot.anchor) slot.anchor->hide();
	if (slot.card) slot.card->hide();
	if (slot.startOverBtn) slot.startOverBtn->hide();
	if (slot.cardStopBtn) slot.cardStopBtn->hide();
}

void Sidebar::updatePool() {
	if (_logEntries.isEmpty()) {
		for (auto &s : _aiPool) unbindAiSlot(s);
		for (auto &s : _cardPool) unbindCardSlot(s);
		if (_bottomSpacer) {
			_bottomSpacer->moveToLeft(0, 0);
			_logInner->resize(qMax(1, _logInner->width()), _scroll->height());
		}
		return;
	}

	const auto scrollTop = _scroll->scrollTop();
	const auto viewportH = _scroll->height();
	const auto scrollBottom = scrollTop + viewportH;

	auto firstIdx = findFirstVisible(scrollTop);
	auto lastIdx = findFirstVisible(scrollBottom);
	lastIdx = qMin(lastIdx + 1, _logEntries.size() - 1);

	const auto overscan = 3;
	firstIdx = qMax(0, firstIdx - overscan);
	lastIdx = qMin(_logEntries.size() - 1, lastIdx + overscan);

	_lastPoolFirstIdx = firstIdx;
	_lastPoolLastIdx = lastIdx;

	int aiNeeded = 0;
	int cardNeeded = 0;
	for (int i = firstIdx; i <= lastIdx; ++i) {
		if (_logEntries[i].cachedHeight <= 0) continue;
		if (_logEntries[i].role == u"user"_q) {
			++cardNeeded;
		} else {
			++aiNeeded;
		}
	}
	ensurePoolCapacity(aiNeeded, cardNeeded);

	for (auto &s : _aiPool) {
		if (s.boundIndex >= 0 && (s.boundIndex < firstIdx || s.boundIndex > lastIdx)) {
			unbindAiSlot(s);
		}
	}
	for (auto &s : _cardPool) {
		if (s.boundIndex >= 0 && (s.boundIndex < firstIdx || s.boundIndex > lastIdx)) {
			if (s.boundIndex != _editingCardSlotIndex) {
				unbindCardSlot(s);
			}
		}
	}

	for (int i = firstIdx; i <= lastIdx; ++i) {
		const auto &entry = _logEntries[i];
		if (entry.cachedHeight <= 0) continue;
		if (entry.role == u"user"_q) {
			CardSlot *existing = nullptr;
			for (auto &s : _cardPool) {
				if (s.boundIndex == i) { existing = &s; break; }
			}
			if (existing) {
				repositionCardSlot(*existing, i);
			} else {
				for (auto &s : _cardPool) {
					if (s.boundIndex < 0) {
						bindCardSlot(s, i);
						break;
					}
				}
			}
		} else {
			PoolSlot *existing = nullptr;
			for (auto &s : _aiPool) {
				if (s.boundIndex == i) { existing = &s; break; }
			}
			if (existing) {
				repositionAiSlot(*existing, i);
			} else {
				for (auto &s : _aiPool) {
					if (s.boundIndex < 0) {
						bindAiSlot(s, i);
						break;
					}
				}
			}
		}
	}

	// Update _logInner size and spacer.
	// Use the real content bottom (including streaming / indicator widgets)
	// so that _logInner never shrinks below visible content and Qt doesn't
	// clamp the scroll position upward.
	const auto innerW = qMax(1, _logInner->width());
	int realBottom = _totalLogHeight;
	if (_streamingThoughtBubble && _streamingThoughtBubble->isVisible()) {
		realBottom = qMax(realBottom, _streamingThoughtBubble->y() + _streamingThoughtBubble->height());
	}
	if (_streamingResponseBubble && _streamingResponseBubble->isVisible()) {
		realBottom = qMax(realBottom, _streamingResponseBubble->y() + _streamingResponseBubble->height());
	}
	if (_routingBubble && _routingBubble->isVisible()) {
		realBottom = qMax(realBottom, _routingBubble->y() + _routingBubble->height());
	}
	if (_draftingBubble && _draftingBubble->isVisible()) {
		realBottom = qMax(realBottom, _draftingBubble->y() + _draftingBubble->height());
	}
	if (_thinkingBubble && _thinkingBubble->isVisible()) {
		realBottom = qMax(realBottom, _thinkingBubble->y() + _thinkingBubble->height());
	}
	if (_explorationBubble && _explorationBubble->isVisible()) {
		realBottom = qMax(realBottom, _explorationBubble->y() + _explorationBubble->height());
	}
	const auto lastUserIdx = lastUserEntryIndex();
	int spacerH = 0;
	if (lastUserIdx >= 0 && lastUserIdx < _cumulativeY.size()) {
		const auto userY = _cumulativeY[lastUserIdx];
		const auto blockH = realBottom - userY;
		spacerH = viewportH - blockH;
	} else {
		spacerH = viewportH - realBottom;
	}
	spacerH = qMax(st::mimicryInputBarPadding * 2, spacerH);
	if (_bottomSpacer) {
		_bottomSpacer->moveToLeft(0, realBottom);
		_bottomSpacer->resize(innerW, spacerH);
	}
	_logInner->resize(innerW, realBottom + spacerH);
	_logHeight = realBottom;

	updateCardPositions();
}

void Sidebar::updateCardPositions() {
	const int scrollTop = _scroll->scrollTop();
	const int scrollAreaTop = st::topBarHeight;
	const int ceilingY = scrollAreaTop;
	const int floorY = _inputBoxRect.isEmpty() ? height() : (_inputBoxRect.y() - kPadding);
	const int cardWidth = userMessageWidth();
	const int dynamicSpacing = qMax(4, int(width() * 0.022));
	_scroll->lower();

	struct BoundCard { int index; CardSlot *slot; };
	QVector<BoundCard> boundCards;
	for (auto &s : _cardPool) {
		if (s.boundIndex >= 0) boundCards.append({s.boundIndex, &s});
	}
	std::sort(boundCards.begin(), boundCards.end(),
		[](const BoundCard &a, const BoundCard &b) { return a.index < b.index; });

	int nextCardTop = floorY + 9999;
	for (int i = boundCards.size() - 1; i >= 0; --i) {
		auto &bc = boundCards[i];
		auto &s = *bc.slot;
		if (!s.anchor || !s.card) continue;

		const int naturalScreenY = s.anchor->y() - scrollTop + scrollAreaTop;
		int screenY = naturalScreenY;
		if (screenY < ceilingY) screenY = ceilingY;
		if (screenY + s.card->height() + dynamicSpacing > nextCardTop) {
			screenY = nextCardTop - s.card->height() - dynamicSpacing;
		}
		nextCardTop = screenY;

		if (screenY > floorY || screenY + s.card->height() <= 0) {
			s.card->hide();
			s.stickyPinned = false;
		} else {
			s.card->setGeometry(kPadding, screenY, cardWidth, s.card->height());
			s.card->show();
			s.card->raise();
			// Floating as a sticky header iff its natural in-flow top
			// scrolled above the ceiling and only the clamp keeps it on
			// screen. Such a card must stay out of the cross-label
			// selection snapshot (see collectVisibleSelectableLabels).
			s.stickyPinned = (naturalScreenY < ceilingY);
		}
	}

	if (_streamingThoughtBubble) _streamingThoughtBubble->raise();
	if (_streamingResponseBubble) _streamingResponseBubble->raise();
	if (_thinkingBubble) _thinkingBubble->raise();
	if (_routingBubble) _routingBubble->raise();
	if (_draftingBubble) _draftingBubble->raise();

	// Inline editor follows its anchor card. We piggyback on
	// updateCardPositions so the editor moves on every scroll without
	// needing its own listener — every scroll already triggers
	// updateCardPositions through `relayoutLog` / pool refresh.
	if (_inlineEditorPanel && _editingCardSlotIndex >= 0) {
		positionInlineEditor();
		_inlineEditorPanel->raise();
	}

	if (_headerOverlay) _headerOverlay->raise();
	_input->raise();
	_sendButton->raise();
	_modelLabel->raise();
	if (_modelArrow) _modelArrow->raise();
	if (_contextMeterLabel) _contextMeterLabel->raise();
	if (_contextRing) _contextRing->raise();
	if (_errorBanner) _errorBanner->raise();
	if (_panelVisible && _chatPanel) {
		// The chat-management panel overlays the whole sidebar; keep it on
		// top when the input row gets re-raised by a log clear/update —
		// otherwise the send button and input punch through it.
		_chatPanel->raise();
	}
}

void Sidebar::resizeVisiblePoolSlots() {
	const auto w = availableTextWidth();
	const auto userW = userMessageWidth();
	const auto x = contentLeftOffset();
	if (w <= 0 || userW <= 0) return;

	const int spacing = qMax(4, int(width() * 0.022));
	const auto scrollTop = _scroll->scrollTop();
	const auto viewportH = _scroll->height();

	// The user can't scroll mid-resize, so only on-screen blocks need
	// physics — that's what keeps this O(visible) instead of O(whole log).
	// A "block" is anything that owns a row in `_logInner`'s vertical stack:
	// a pool slot (AI bubble / user card — virtualized, so only the visible
	// ones are bound) OR an exploration wrapper (persistent, sits between pool
	// entries). Gathering wrappers here is what stops entries under a wrapper
	// from sliding over it mid-drag — the wrapper is now a first-class block
	// with its own height in the stack.
	struct Block {
		QWidget *widget = nullptr;
		int newHeight = 0;
		int targetX = 0;
		int aiIdx = -1;
		int cardIdx = -1;
		int fxIdx = -1;
		bool isWrapper = false;
	};
	QVector<Block> blocks;
	for (int i = 0; i < int(_aiPool.size()); ++i) {
		auto &s = _aiPool[i];
		if (s.boundIndex < 0 || !s.bubble) continue;
		const auto &role = _logEntries[s.boundIndex].role;
		const auto isAction = (role == u"action_pending"_q
			|| role == u"action_sent"_q
			|| role == u"action_declined"_q);
		Block b;
		b.widget = s.bubble;
		b.targetX = isAction ? kPadding : x;
		b.aiIdx = i;
		blocks.append(b);
	}
	for (int i = 0; i < int(_cardPool.size()); ++i) {
		auto &s = _cardPool[i];
		if (s.boundIndex < 0 || !s.anchor) continue;
		Block b;
		b.widget = s.anchor;
		b.targetX = kPadding;
		b.cardIdx = i;
		blocks.append(b);
	}
	for (int i = 0; i < int(_finishedExplorations.size()); ++i) {
		auto &fx = _finishedExplorations[i];
		if (!fx.bubble) continue;
		Block b;
		b.widget = fx.bubble;
		b.targetX = fx.bubble->x();
		b.isWrapper = true;
		b.fxIdx = i;
		blocks.append(b);
	}
	if (_explorationBubble) {
		Block b;
		b.widget = _explorationBubble;
		b.targetX = _explorationBubble->x();
		b.isWrapper = true;
		blocks.append(b);
	}
	if (blocks.isEmpty()) return;

	// Layout is consistent at frame start, so current-Y order == logical
	// order. Keep only the blocks that intersect the viewport.
	std::sort(blocks.begin(), blocks.end(),
		[](const Block &a, const Block &b) {
			return a.widget->y() < b.widget->y();
		});
	QVector<Block> vis;
	for (const auto &b : blocks) {
		const int by = b.widget->y();
		const int bh = b.widget->height();
		if (by < scrollTop + viewportH && by + bh > scrollTop) {
			vis.append(b);
		}
	}
	if (vis.isEmpty()) return;

	// Capture the anchor BEFORE re-measuring. Normally pin the top visible
	// block's top in place (growth flows downward, off-screen); but if the
	// viewport is parked at the absolute bottom, pin the bottom block's bottom
	// instead so the latest content stays put and growth flows up off the top.
	const bool atBottom = (_scroll->scrollTopMax() > 0)
		&& (scrollTop >= _scroll->scrollTopMax() - 2);
	const int anchorTop = vis.front().widget->y();
	const int anchorBottom = vis.back().widget->y()
		+ vis.back().widget->height();

	// Re-measure each visible block at the new width. Pool slots re-wrap their
	// labels; wrappers just re-fit their frame (header re-wrap + bubble width)
	// — their cached inner height is stable mid-drag, so this stays cheap.
	for (auto &b : vis) {
		if (b.isWrapper) {
			if (b.fxIdx >= 0) {
				// recount=false: re-fit the frame only. recountSpacer /
				// relayoutAiTurns are deferred to the settle-commit so the
				// drag stays O(visible) instead of paying that cost per
				// wrapper per frame.
				layoutFinishedExploration(_finishedExplorations[b.fxIdx], false);
			}
			b.newHeight = b.widget->height();
			continue;
		}
		if (b.aiIdx >= 0) {
			auto &s = _aiPool[b.aiIdx];
			const auto &entry = _logEntries[s.boundIndex];
			if (entry.role == u"thought"_q) {
				s.summary->resizeToWidth(qMax(1, w - 20));
				s.content->resizeToWidth(w);
				s.chevron->moveToLeft(
					s.summary->naturalWidth() + 4,
					(s.summary->height() - s.chevron->height()) / 2 + 1);
				b.newHeight = entry.expanded
					? (s.summary->height() + 2 + s.content->height())
					: s.summary->height();
				s.bubble->resize(w, b.newHeight);
			} else if (entry.role == u"action_pending"_q
				|| entry.role == u"action_sent"_q
				|| entry.role == u"action_declined"_q) {
				layoutActionCard(s, s.boundIndex);
				b.newHeight = s.bubble->height();
			} else {
				s.label->resizeToWidth(w);
				b.newHeight = s.label->height();
				s.bubble->resize(w, b.newHeight);
			}
		} else if (b.cardIdx >= 0) {
			auto &s = _cardPool[b.cardIdx];
			if (s.boundIndex == _editingCardSlotIndex) {
				b.newHeight = s.anchor->height();
				continue;
			}
			s.label->resizeToWidth(qMax(1, userW - kMsgPadding * 4 - 40));
			const auto lineH = st::mimicryLogUser.style.font->height;
			const auto maxTextH = lineH * kUserCardMaxLines;
			*s.isTruncated = s.label->height() > maxTextH;
			const auto textH = *s.isTruncated ? maxTextH : s.label->height();
			b.newHeight = textH + kMsgPadding * 4;
			s.card->resize(userW, b.newHeight);
			s.anchor->resize(userW, b.newHeight);
		}
	}

	// Place blocks from the pinned anchor. moveToLeft keeps a user card's RTL
	// mirroring; AI bubbles and wrappers were always placed with plain move().
	const auto place = [&](const Block &b, int top) {
		if (b.cardIdx >= 0) {
			_cardPool[b.cardIdx].anchor->moveToLeft(kPadding, top);
		} else {
			b.widget->move(b.targetX, top);
		}
	};
	if (atBottom) {
		int bottom = anchorBottom;
		for (int i = vis.size() - 1; i >= 0; --i) {
			const int top = bottom - vis[i].newHeight;
			place(vis[i], top);
			bottom = top - spacing;
		}
	} else {
		int top = anchorTop;
		for (int i = 0; i < vis.size(); ++i) {
			place(vis[i], top);
			top += vis[i].newHeight + spacing;
		}
	}

	// Grow _logInner if the visible stack now reaches past its bottom.
	int lowest = 0;
	for (const auto &b : vis) {
		lowest = qMax(lowest, b.widget->y() + b.newHeight);
	}
	lowest += spacing;
	if (lowest > _logInner->height()) {
		_logInner->resize(_logInner->width(), lowest);
	}
}

void Sidebar::_performResizeCommit() {
	if (!_resizePending) return;
	if (crl::now() - _lastFullRemeasureMs < 180) {
		base::call_delayed(200, this, [=] {
			_performResizeCommit();
		});
		return;
	}
	_resizePending = false;

	const auto st = _scroll->scrollTop();

	// Find anchor from actual widget positions (set by resizeVisiblePoolSlots),
	// not from stale _cumulativeY.
	int anchorIdx = -1;
	int anchorWidgetY = 0;
	for (const auto &s : _aiPool) {
		if (s.boundIndex >= 0 && s.bubble && s.bubble->y() + 1 >= st) {
			if (anchorIdx < 0 || s.boundIndex < anchorIdx) {
				anchorIdx = s.boundIndex;
				anchorWidgetY = s.bubble->y();
			}
		}
	}
	for (const auto &s : _cardPool) {
		if (s.boundIndex >= 0 && s.anchor && s.anchor->y() + 1 >= st) {
			if (anchorIdx < 0 || s.boundIndex < anchorIdx) {
				anchorIdx = s.boundIndex;
				anchorWidgetY = s.anchor->y();
			}
		}
	}
	const auto pixelOffset = st - anchorWidgetY;

	const auto w = availableTextWidth();
	if (w != _lastCommittedTextWidth) {
		_lastCommittedTextWidth = w;
		remeasureAllEntries();
	}
	updatePool();

	if (anchorIdx >= 0 && anchorIdx < _cumulativeY.size()) {
		_scroll->scrollToY(_cumulativeY[anchorIdx] + pixelOffset);
	}
}

void Sidebar::remeasureAllEntries() {
	const auto w = availableTextWidth();
	for (auto &entry : _logEntries) {
		entry.cachedHeight = measureEntryHeight(entry.role, entry.text, w, entry.expanded);
	}
	rebuildCumulativeY();
}

void Sidebar::appendToLog(const QString &role, const QString &text) {
	const bool isUser = (role == u"user"_q);

	// Exploration markers and the inner items that fall between them
	// don't go through the pool — they mutate the static wrapper
	// machinery instead. Live streaming flow doesn't take this branch
	// (startExploration / endExploration / finalizeStreamingThought
	// touch _displayLog directly); only `loadChat` replay does, by
	// calling `appendToLog` for every persisted entry in turn.
	if (role == u"exploration_start"_q) {
		_displayLog.append({ role, text });
		replayBuildWrapperStart(text);
		return;
	}
	if (role == u"exploration_end"_q) {
		_displayLog.append({ role, text });
		replayBuildWrapperEnd(text);
		return;
	}
	if (role == u"responded"_q) {
		// UI-only marker carrying a turn's "Responded in X.Xs" seconds so it
		// survives reload. Keep it in _displayLog (re-persist) but never pool
		// it; bind it to the most recent user entry — the turn it ends.
		_displayLog.append({ role, text });
		int uidx = -1;
		for (int i = _logEntries.size(); i-- > 0;) {
			if (_logEntries[i].role == u"user"_q) { uidx = i; break; }
		}
		if (uidx >= 0) _turnDurationSec[uidx] = text.toDouble();
		return;
	}
	if (_replayActiveWrapperIdx >= 0
		&& (role == u"thought"_q || role == u"grep"_q)) {
		_displayLog.append({ role, text });
		// `_contextLog` is overwritten from `data.contextLog` after
		// the loadChat replay loop, so we don't bother appending
		// here — the persisted contextLog is the authoritative one.
		replayBuildInnerEntry(role, text);
		return;
	}

	_displayLog.append({ role, text });

	if (isUser) {
		collapseOldJobs();
	}
	if (role != u"system"_q) {
		_contextLog.append({ role, text });
	}

	const auto w = availableTextWidth();
	const int spacing = qMax(4, int(width() * 0.022));
	const auto h = measureEntryHeight(role, text, w);

	LogEntry entry;
	entry.role = role;
	entry.text = text;
	entry.cachedHeight = h;
	_logEntries.append(entry);

	const auto naturalY = _cumulativeY.isEmpty()
		? spacing
		: (_cumulativeY.last() + _logEntries[_logEntries.size() - 2].cachedHeight + spacing);
	// Clamp the new pool slot's Y to live below any non-pool widgets
	// that are currently rendered (the exploration wrapper after
	// exploration_end, the routing/drafting indicators while they're
	// alive). _logHeight tracks the actual visual bottom, so using it
	// as a floor stops fresh pool entries from being drawn behind
	// those live widgets.
	const auto newY = qMax(naturalY, _logHeight + spacing);
	_cumulativeY.append(newY);
	_totalLogHeight = newY + h + spacing;

	// Bump the placement anchor too. Without this, helpers that run
	// before the next dispatcher event (notably appendThinkingBubble
	// from sendRequest, which fires right after appendToLog(user) and
	// reads `_logHeight` to decide where to put the dots indicator)
	// see a stale value pointing at the previous turn's last live
	// widget and place the new bubble on top of the just-added pool
	// entry. Routing eventually corrects itself via the dispatcher
	// refresh, but the moment of overlap is what reads as "planning
	// next moves landed in the wrong place".
	_logHeight = qMax(_logHeight, newY + h);

	updatePool();
	scheduleScrollToBottom(isUser);
}

void Sidebar::truncateLogFromBubble(not_null<QWidget*>, const QString &originalText, const QString &newText) {
	int cardIndex = -1;
	for (size_t i = 0; i < _userCards.size(); ++i) {
		if (_userCards[i].text == originalText) {
			cardIndex = int(i);
			break;
		}
	}
	if (cardIndex < 0) return;

	while (_userCards.size() > size_t(cardIndex + 1)) {
		auto &c = _userCards.back();
		if (c.anchor) c.anchor->deleteLater();
		if (c.card) c.card->deleteLater();
		_userCards.pop_back();
	}

	_userCards[cardIndex].text = newText;
	if (_userCards[cardIndex].label) {
		_userCards[cardIndex].label->setText(newText);
		const auto userWidth = userMessageWidth();
		_userCards[cardIndex].label->resizeToWidth(userWidth - kMsgPadding * 4);
		const auto lineH = st::mimicryLogUser.style.font->height;
		const auto maxTextH = lineH * kUserCardMaxLines;
		const auto textH = qMin(_userCards[cardIndex].label->height(), maxTextH);
		int cardHeight = textH + kMsgPadding * 4;
		if (_userCards[cardIndex].card) _userCards[cardIndex].card->resize(userWidth, cardHeight);
		if (_userCards[cardIndex].anchor) _userCards[cardIndex].anchor->resize(userWidth, cardHeight);
	}

	int displayIdx = -1;
	for (int i = 0; i < _displayLog.size(); ++i) {
		if (_displayLog[i].first == u"user"_q && _displayLog[i].second == originalText) {
			displayIdx = i;
			break;
		}
	}
	if (displayIdx >= 0) {
		_displayLog.resize(displayIdx + 1);
		_displayLog[displayIdx].second = newText;
	}
	int contextIdx = -1;
	for (int i = 0; i < _contextLog.size(); ++i) {
		if (_contextLog[i].first == u"user"_q && _contextLog[i].second == originalText) {
			contextIdx = i;
			break;
		}
	}
	if (contextIdx >= 0) {
		_contextLog.resize(contextIdx + 1);
		_contextLog[contextIdx].second = newText;
	}

	_lastUserMessageText = newText;
	_pendingThoughtContent = nullptr;
	_pendingThoughtText.clear();
	relayoutLog();
}

void Sidebar::resendFromCard(int entryIndex, const QString &newText) {
	// Pool-based version: `entryIndex` is the index into `_logEntries`
	// of the user message to resend from. Anything strictly past this
	// entry (later messages, AI responses, exploration wrappers,
	// streaming bubbles, indicators) is wiped and the AI is asked to
	// regenerate from this point with `newText`. If `newText` equals
	// the current entry text, this is a "start over" — same prompt,
	// fresh response.
	if (entryIndex < 0
		|| entryIndex >= _logEntries.size()
		|| _logEntries[entryIndex].role != u"user"_q) {
		return;
	}

	closeInlineEditor();

	// If we're a mirror of an in-flight parent stream, edit /
	// start-over inside the fork is one of the documented unlink
	// triggers — drop the mirror entry so subsequent parent events
	// stop being routed here. The parent stream keeps going.
	if (_foregroundIsMirror) {
		unlinkForegroundMirror();
	}

	// Cancel any in-flight stream. We restore _loading to false here
	// so the toggleStopMode(false) call cleanly resets the send button
	// before we flip it back to "stopping" below for the new request.
	if (!_streamRequestId.isEmpty()) {
		Mimicry::Rpc::CancelStreaming(_streamRequestId);
		_streamRequestId.clear();
	}
	_loading = false;
	_lastGenerationAborted = false;
	toggleStopMode(false);

	// Resolve the user-message ordinal so we can find the matching
	// entry in the (separately-indexed) display + context logs. The
	// display log includes exploration markers that don't appear in
	// `_logEntries`, so we count user roles instead of sharing
	// indices.
	int userOrdinal = -1;
	{
		int seen = 0;
		for (int i = 0; i <= entryIndex; ++i) {
			if (_logEntries[i].role == u"user"_q) {
				if (i == entryIndex) {
					userOrdinal = seen;
					break;
				}
				++seen;
			}
		}
	}
	if (userOrdinal < 0) return;

	{
		int seen = 0;
		int cutIdx = -1;
		for (int i = 0; i < _displayLog.size(); ++i) {
			if (_displayLog[i].first == u"user"_q) {
				if (seen == userOrdinal) { cutIdx = i; break; }
				++seen;
			}
		}
		if (cutIdx >= 0) {
			_displayLog.resize(cutIdx + 1);
			_displayLog[cutIdx].second = newText;
		}
	}
	{
		int seen = 0;
		int cutIdx = -1;
		for (int i = 0; i < _contextLog.size(); ++i) {
			if (_contextLog[i].first == u"user"_q) {
				if (seen == userOrdinal) { cutIdx = i; break; }
				++seen;
			}
		}
		if (cutIdx >= 0) {
			_contextLog.resize(cutIdx + 1);
			_contextLog[cutIdx].second = newText;
		}
	}

	// Cleanup non-pool widgets that live below the kept entry.
	// Pool widgets (slot anchors / bubbles) stay alive — they'll
	// rebind via `updatePool` once `_logEntries` is truncated.
	const auto cutoffY = (entryIndex < _cumulativeY.size())
		? _cumulativeY[entryIndex] + _logEntries[entryIndex].cachedHeight
		: 0;
	const auto kids = _logInner->children();
	for (auto *child : kids) {
		auto *w = qobject_cast<QWidget*>(child);
		if (!w || w == _bottomSpacer) continue;
		bool isPool = false;
		for (auto &ap : _aiPool) {
			if (ap.bubble == w) { isPool = true; break; }
		}
		if (!isPool) {
			for (auto &cp : _cardPool) {
				if (cp.anchor == w) { isPool = true; break; }
			}
		}
		if (isPool) continue;
		if (w->y() + 2 >= cutoffY) {
			w->deleteLater();
		}
	}

	// Reset every piece of streaming / exploration / indicator state
	// since the matching widgets just got `deleteLater`-ed.
	_collapsibleThoughts.clear();
	_finishedExplorations.clear();
	_finishedInnerThoughts.clear();
	closeActiveExplorationOnError();
	_streamingThoughtTimer.cancel();
	_streamingThoughtBubble = nullptr;
	_streamingThoughtLabel = nullptr;
	_streamingThoughtHeader = nullptr;
	_streamingThoughtChevron = nullptr;
	_streamingResponseBubble = nullptr;
	_streamingResponseLabel = nullptr;
	_streamingThoughtText.clear();
	_streamingResponseText.clear();
	_pendingThoughtContent = nullptr;
	_pendingThoughtText.clear();
	_expectNewThoughtBlock = false;
	_pendingThoughtClose = false;
	_thinkingTimer.cancel();
	_thinkingLabel = nullptr;
	if (_thinkingBubble) {
		_thinkingBubble->deleteLater();
		_thinkingBubble = nullptr;
	}
	_routingTimer.cancel();
	_routingLabel = nullptr;
	if (_routingBubble) {
		_routingBubble->deleteLater();
		_routingBubble = nullptr;
	}
	_draftingTimer.cancel();
	_draftingLabel = nullptr;
	if (_draftingBubble) {
		_draftingBubble->deleteLater();
		_draftingBubble = nullptr;
	}
	_grepDotsTimer.cancel();
	_activeGreps.clear();

	// Truncate pool model + remeasure the kept user entry.
	_logEntries[entryIndex].text = newText;
	for (auto &s : _cardPool) {
		if (s.boundIndex == entryIndex && s.label) {
			s.label->setText(newText);
			break;
		}
	}
	while (_logEntries.size() > entryIndex + 1) {
		_logEntries.pop_back();
	}
	for (auto &s : _aiPool) {
		if (s.boundIndex > entryIndex) unbindAiSlot(s);
	}
	for (auto &s : _cardPool) {
		if (s.boundIndex > entryIndex) unbindCardSlot(s);
	}
	{
		const auto w = availableTextWidth();
		_logEntries[entryIndex].cachedHeight = measureEntryHeight(
			u"user"_q,
			newText,
			w);
	}
	rebuildCumulativeY();
	_logHeight = _totalLogHeight;

	// Mirror the pool-managed last-user-anchor pointer so the rest of
	// the codebase (cards physics, scroll-anchoring) keeps working.
	_lastUserBubble = nullptr;
	for (auto &s : _cardPool) {
		if (s.boundIndex == entryIndex) {
			_lastUserBubble = s.anchor;
			break;
		}
	}

	relayoutLog();
	recountSpacer();
	updateCardsPhysics();

	_loading = true;
	_lastSendWasResend = true;
	_lastUserMessageText = newText;
	toggleStopMode(true);
	appendThinkingBubble();
	sendChatRequestStream(newText,
		[=](const QString &) {},
		[=](const QString &) {},
		[=] {});
	saveCurrentChat();
}

// --- Inline editor over a user card --------------------------------

int Sidebar::inlineEditorPanelHeight() const {
	if (!_inlineEditorField) {
		return 0;
	}
	// Editor body = field height + a bottom row that mirrors the main
	// compose bar (model label space + send button). We use the same
	// padding constants as the main input so the visual rhythm is
	// consistent.
	const auto pad = st::mimicryInputBarPadding;
	const auto innerPad = 6;
	const auto bottomRow = kBottomRowHeight;
	return innerPad
		+ _inlineEditorField->height()
		+ pad
		+ bottomRow
		+ pad;
}

bool Sidebar::inlineEditorContainsGlobalPos(const QPoint &globalPos) const {
	if (!_inlineEditorPanel) return false;
	const auto local = _inlineEditorPanel->mapFromGlobal(globalPos);
	if (_inlineEditorPanel->rect().contains(local)) return true;
	if (_inlineEditorShadow) {
		const auto sl = _inlineEditorShadow->mapFromGlobal(globalPos);
		if (_inlineEditorShadow->rect().contains(sl)) return true;
	}
	return false;
}

void Sidebar::openInlineEditor(int logEntryIndex) {
	if (logEntryIndex < 0 || logEntryIndex >= _logEntries.size()) {
		return;
	}
	if (_logEntries[logEntryIndex].role != u"user"_q) {
		return;
	}
	if (_editingCardSlotIndex == logEntryIndex && _inlineEditorPanel) {
		return;
	}
	closeInlineEditor();

	_editingCardSlotIndex = logEntryIndex;
	_inlineEditorOriginalText = _logEntries[logEntryIndex].text;

	const auto userW = userMessageWidth();
	const auto fieldMaxH = qMax(40, st::mimicryLogUser.style.font->height
		* 12 + st::mimicryInput.textMargins.top()
		+ st::mimicryInput.textMargins.bottom());

	// Shadow widget — sits behind the panel. Bigger than the panel
	// by `kShadowMargin` on every side so the painted gradient has
	// somewhere to live.
	const auto kShadowMargin = 6;
	_inlineEditorShadow = Ui::CreateChild<Ui::RpWidget>(this);
	_inlineEditorShadow->setAttribute(Qt::WA_TransparentForMouseEvents, true);
	_inlineEditorShadow->paintRequest() | rpl::on_next(
		[w = QPointer<Ui::RpWidget>(_inlineEditorShadow)](QRect) {
			if (!w) return;
			Painter p(w);
			p.setRenderHint(QPainter::Antialiasing);
			p.setPen(Qt::NoPen);
			// Layered translucent rounded rects: fakes a soft shadow
			// without resorting to QGraphicsDropShadowEffect (which
			// has performance + repaint quirks under our parent).
			for (int i = 0; i < 6; ++i) {
				QColor c(0, 0, 0, 18 - i * 3);
				if (c.alpha() <= 0) break;
				p.setBrush(c);
				p.drawRoundedRect(
					QRectF(w->rect()).adjusted(i, i + 1, -i, -i + 1),
					st::mimicryInputBarRadius + 4 - i,
					st::mimicryInputBarRadius + 4 - i);
			}
		}, _inlineEditorShadow->lifetime());

	_inlineEditorPanel = Ui::CreateChild<Ui::RpWidget>(this);
	_inlineEditorPanel->paintRequest() | rpl::on_next(
		[w = QPointer<Ui::RpWidget>(_inlineEditorPanel)](QRect) {
			if (!w) return;
			Painter p(w);
			p.setRenderHint(QPainter::Antialiasing);
			auto border = st::windowFg->c;
			border.setAlphaF(0.30);
			const auto pw = 1.5;
			p.setBrush(st::historyComposeAreaBg);
			p.setPen(QPen(border, pw));
			const auto half = pw / 2.0;
			p.drawRoundedRect(
				QRectF(w->rect()).adjusted(half, half, -half, -half),
				st::mimicryInputBarRadius,
				st::mimicryInputBarRadius);
		}, _inlineEditorPanel->lifetime());

	{
		TextWithTags initial;
		initial.text = _inlineEditorOriginalText;
		_inlineEditorField = Ui::CreateChild<Ui::InputField>(
			_inlineEditorPanel.data(),
			st::mimicryInput,
			Ui::InputField::Mode::MultiLine,
			rpl::single(QString()),
			initial);
	}
	_inlineEditorField->setSubmitSettings(
		Ui::InputField::SubmitSettings::Enter);
	_inlineEditorField->setMinHeight(st::mimicryInput.heightMin);
	_inlineEditorField->setMaxHeight(fieldMaxH);
	_inlineEditorField->show();

	_inlineEditorSend = Ui::CreateChild<Ui::IconButton>(
		_inlineEditorPanel.data(),
		st::mimicrySendIcon);
	_inlineEditorSend->show();
	_inlineEditorSend->setClickedCallback([this] {
		commitInlineEditor();
	});

	// Esc inside the field discards the edit. Enter (without Shift)
	// triggers the destructive-commit confirmation modal. Both
	// callbacks defer their effect through `base::call_delayed(0)`
	// so the rpl machinery isn't destroyed (via
	// `_inlineEditorLifetime.destroy()` inside `closeInlineEditor`)
	// while it's still in the middle of dispatching the same event.
	_inlineEditorField->cancelled() | rpl::on_next([this] {
		base::call_delayed(0, this, [this] {
			closeInlineEditor();
		});
	}, _inlineEditorLifetime);
	_inlineEditorField->submits() | rpl::on_next(
		[this](Qt::KeyboardModifiers) {
			base::call_delayed(0, this, [this] {
				commitInlineEditor();
			});
		}, _inlineEditorLifetime);
	// Re-position whenever the user types and the field re-grows.
	_inlineEditorField->heightChanges() | rpl::on_next([this] {
		base::call_delayed(0, this, [this] {
			onInlineEditorFieldHeightChanged();
		});
	}, _inlineEditorLifetime);

	// Initial cached height from current field height.
	_inlineEditorField->resize(
		userW - kPadding * 2,
		_inlineEditorField->height());
	_inlineEditorPanel->resize(userW, inlineEditorPanelHeight());
	_inlineEditorShadow->resize(
		userW + kShadowMargin * 2,
		inlineEditorPanelHeight() + kShadowMargin * 2);

	_inlineEditorCachedHeight = _inlineEditorPanel->height();
	_logEntries[logEntryIndex].cachedHeight = _inlineEditorCachedHeight;
	rebuildCumulativeY();
	updatePool();

	positionInlineEditor();

	_inlineEditorPanel->show();
	_inlineEditorPanel->raise();
	_inlineEditorShadow->show();
	_inlineEditorShadow->stackUnder(_inlineEditorPanel);

	_inlineEditorField->setFocus();

	if (!_inlineEditorClickOutsideFilterInstalled) {
		// qApp filter is already permanently installed in setupUI
		// for hover tracking; just flag intent so the click-outside
		// branch wakes up.
		_inlineEditorClickOutsideFilterInstalled = true;
	}
}

void Sidebar::onInlineEditorFieldHeightChanged() {
	if (!_inlineEditorPanel || _editingCardSlotIndex < 0) return;
	const auto userW = userMessageWidth();
	const auto kShadowMargin = 6;
	if (_inlineEditorField) {
		_inlineEditorField->resize(
			userW - kPadding * 2,
			_inlineEditorField->height());
	}
	const auto h = inlineEditorPanelHeight();
	_inlineEditorPanel->resize(userW, h);
	if (_inlineEditorShadow) {
		_inlineEditorShadow->resize(
			userW + kShadowMargin * 2,
			h + kShadowMargin * 2);
	}
	if (h != _inlineEditorCachedHeight) {
		_inlineEditorCachedHeight = h;
		if (_editingCardSlotIndex < _logEntries.size()) {
			_logEntries[_editingCardSlotIndex].cachedHeight = h;
			rebuildCumulativeY();
			updatePool();
		}
	}
	positionInlineEditor();
}

void Sidebar::positionInlineEditor() {
	if (!_inlineEditorPanel || _editingCardSlotIndex < 0) return;
	// Find the card slot for the entry being edited so we can
	// piggyback off `updateCardPositions`'s screen-space placement.
	CardSlot *slot = nullptr;
	for (auto &s : _cardPool) {
		if (s.boundIndex == _editingCardSlotIndex) { slot = &s; break; }
	}
	if (!slot || !slot->card) {
		// The card scrolled out of view and the pool unbound it.
		// Hide the editor for now; it'll get repositioned the moment
		// the user scrolls the card back into view (the next
		// `updatePool` call rebinds and our `bindCardSlot` keeps the
		// editing-slot's boundIndex in sync).
		if (_inlineEditorPanel) _inlineEditorPanel->hide();
		if (_inlineEditorShadow) _inlineEditorShadow->hide();
		return;
	}

	const auto kShadowMargin = 6;
	const auto cardX = slot->card->x();
	const auto cardY = slot->card->y();

	// Lay out children inside the panel.
	const auto pad = st::mimicryInputBarPadding;
	const auto innerPad = 6;
	if (_inlineEditorField) {
		_inlineEditorField->moveToLeft(
			pad + innerPad - st::mimicryInput.textMargins.left(),
			innerPad);
	}
	if (_inlineEditorSend) {
		const auto bottomRowY = _inlineEditorPanel->height()
			- pad
			- _inlineEditorSend->height()
			+ 2;
		_inlineEditorSend->moveToRight(
			pad + pad,
			bottomRowY,
			_inlineEditorPanel->width());
	}

	_inlineEditorPanel->move(cardX, cardY);
	_inlineEditorPanel->show();
	_inlineEditorPanel->raise();
	if (_inlineEditorShadow) {
		_inlineEditorShadow->move(cardX - kShadowMargin, cardY - kShadowMargin);
		_inlineEditorShadow->show();
		_inlineEditorShadow->stackUnder(_inlineEditorPanel);
	}
}

void Sidebar::closeInlineEditor() {
	if (_editingCardSlotIndex < 0
		&& !_inlineEditorPanel
		&& !_inlineEditorShadow) {
		return;
	}
	const auto editedIdx = _editingCardSlotIndex;
	_editingCardSlotIndex = -1;
	_inlineEditorOriginalText.clear();
	_inlineEditorCachedHeight = 0;
	_inlineEditorLifetime.destroy();

	if (_inlineEditorClickOutsideFilterInstalled) {
		// Filter is permanently installed for hover tracking; just
		// drop our intent flag, do NOT call removeEventFilter (it
		// would kill the hover/leave path for everyone).
		_inlineEditorClickOutsideFilterInstalled = false;
	}

	if (_inlineEditorPanel) {
		_inlineEditorPanel->hide();
		_inlineEditorPanel->deleteLater();
		_inlineEditorPanel = nullptr;
	}
	if (_inlineEditorShadow) {
		_inlineEditorShadow->hide();
		_inlineEditorShadow->deleteLater();
		_inlineEditorShadow = nullptr;
	}
	_inlineEditorField = nullptr;
	_inlineEditorSend = nullptr;

	if (editedIdx >= 0 && editedIdx < _logEntries.size()) {
		// Restore the entry's natural height so the card collapses
		// back to its text-driven size and cards below stop being
		// pushed down by the editor's footprint.
		const auto w = availableTextWidth();
		_logEntries[editedIdx].cachedHeight = measureEntryHeight(
			_logEntries[editedIdx].role,
			_logEntries[editedIdx].text,
			w);
		rebuildCumulativeY();
		updatePool();
	}
}

void Sidebar::commitInlineEditor() {
	if (!_inlineEditorField || _editingCardSlotIndex < 0) return;
	const auto newText = _inlineEditorField->getLastText().trimmed();
	if (newText.isEmpty()) {
		// Empty submit = discard, same as click-outside.
		closeInlineEditor();
		return;
	}
	if (newText == _inlineEditorOriginalText) {
		// No change — treat as discard. Avoids an unnecessary
		// confirmation modal + regeneration round-trip.
		closeInlineEditor();
		return;
	}
	confirmAndCommitEdit(_editingCardSlotIndex, newText);
}

void Sidebar::confirmAndCommitEdit(int logEntryIndex, const QString &newText) {
	if (!_historyWidget) return;
	if (logEntryIndex < 0 || logEntryIndex >= _logEntries.size()) return;
	const auto controller = _historyWidget->controller();
	_inlineEditorModalShowing = true;
	controller->show(Ui::MakeConfirmBox({
		.text = u"Editing this message will discard everything below it"
			" and regenerate the response from this point. Continue?"_q,
		.confirmed = crl::guard(this, [=](Fn<void()> close) {
			_inlineEditorModalShowing = false;
			close();
			resendFromCard(logEntryIndex, newText);
		}),
		.cancelled = crl::guard(this, [=](Fn<void()> close) {
			_inlineEditorModalShowing = false;
			close();
		}),
		.confirmText = u"Edit"_q,
		.confirmStyle = &st::attentionBoxButton,
		.title = u"Discard messages?"_q,
	}));
}

void Sidebar::confirmAndStartOver(int logEntryIndex) {
	if (!_historyWidget) return;
	if (logEntryIndex < 0 || logEntryIndex >= _logEntries.size()) return;
	const auto controller = _historyWidget->controller();
	const auto sameText = _logEntries[logEntryIndex].text;
	_inlineEditorModalShowing = true;
	controller->show(Ui::MakeConfirmBox({
		.text = u"Starting over will discard everything below this"
			" message and regenerate the response. Continue?"_q,
		.confirmed = crl::guard(this, [=](Fn<void()> close) {
			_inlineEditorModalShowing = false;
			close();
			resendFromCard(logEntryIndex, sameText);
		}),
		.cancelled = crl::guard(this, [=](Fn<void()> close) {
			_inlineEditorModalShowing = false;
			close();
		}),
		.confirmText = u"Start over"_q,
		.confirmStyle = &st::attentionBoxButton,
		.title = u"Discard messages?"_q,
	}));
}

// ═════════════════════ AI BUBBLE 3-DOT MENU ════════════════════════

QString Sidebar::makeForkChatName(const QString &original) const {
	// "Foo" → "Foo (fork)" the first time, "Foo (fork 2)" / "Foo
	// (fork 3)" / ... afterwards. We pick the smallest free suffix
	// against the in-memory `_chatIndex` instead of touching disk.
	const auto base = original.isEmpty() ? u"New chat"_q : original;
	auto candidate = base + u" (fork)"_q;
	const auto exists = [&](const QString &name) {
		for (const auto &m : _chatIndex) {
			if (m.name == name) return true;
		}
		return false;
	};
	if (!exists(candidate)) return candidate;
	for (int n = 2; n < 999; ++n) {
		candidate = base + u" (fork %1)"_q.arg(n);
		if (!exists(candidate)) return candidate;
	}
	return base + u" (fork)"_q;
}

QString Sidebar::smartFormatEntryRange(
		int firstEntryIdx,
		int lastEntryIdx) const {
	// Walks the persisted display log (NOT the pool model) so the
	// formatter sees exploration markers and inner thought/grep rows
	// that the pool intentionally hides. Each role gets a stamp the
	// human-eyed Telegram message reader can scan quickly:
	//
	//   user        → leading "> " block
	//   assistant   → plain paragraph
	//   thought     → "[Thought, X.Xs]" header + indented body
	//   grep        → "[grepped 'foo' in @bar]"
	//   action_*    → "[message → @target] body"
	//   exploration → bracket section header
	//
	// `firstEntryIdx`/`lastEntryIdx` are inclusive `_displayLog`
	// indices. A negative `lastEntryIdx` means "to the end of the
	// log". Out-of-range values clamp to the log boundaries.
	const int firstIdx = qMax(0, firstEntryIdx);
	const int lastIdx = (lastEntryIdx < 0)
		? _displayLog.size() - 1
		: qMin(_displayLog.size() - 1, lastEntryIdx);
	if (firstIdx > lastIdx) return QString();

	QStringList chunks;
	const auto stripPrefix = [](const QString &text, const QChar sep) {
		const auto idx = text.indexOf(sep);
		if (idx < 0) {
			return std::pair<QString, QString>{ QString(), text };
		}
		return std::pair<QString, QString>{
			text.left(idx),
			text.mid(idx + 1)
		};
	};
	const auto indentBlock = [](const QString &raw) {
		QStringList out;
		for (const auto &line : raw.split(u'\n')) {
			out.append(u"  "_q + line);
		}
		return out.join(u'\n');
	};

	for (int i = firstIdx; i <= lastIdx; ++i) {
		const auto &p = _displayLog[i];
		const auto &role = p.first;
		const auto &text = p.second;

		if (role == u"user"_q) {
			QStringList lines;
			for (const auto &line : text.split(u'\n')) {
				lines.append(u"> "_q + line);
			}
			chunks.append(lines.join(u'\n'));
		} else if (role == u"assistant"_q) {
			chunks.append(text);
		} else if (role == u"thought"_q) {
			// Persisted shape is "<seconds>|<body>"; split on the
			// first '|' to recover the duration stamp.
			const auto [secStr, body] = stripPrefix(text, u'|');
			const auto header = secStr.isEmpty()
				? u"[Thought]"_q
				: u"[Thought, %1s]"_q.arg(secStr);
			chunks.append(header + u"\n"_q + indentBlock(body));
		} else if (role == u"grep"_q) {
			// Either "grepped 'foo' in bar." (final) or "grepping ..."
			// (still running at snapshot time). Pass through verbatim
			// inside square brackets so the line stays readable.
			chunks.append(u"[%1]"_q.arg(text));
		} else if (role == u"action_pending"_q
			|| role == u"action_sent"_q
			|| role == u"action_declined"_q) {
			// Action entries persist as "<target>\t<message>"
			const auto tabIdx = text.indexOf(u'\t');
			const auto target = (tabIdx >= 0)
				? text.left(tabIdx)
				: QString();
			const auto body = (tabIdx >= 0)
				? text.mid(tabIdx + 1)
				: text;
			QString stamp = u"message"_q;
			if (role == u"action_sent"_q) stamp = u"sent"_q;
			else if (role == u"action_declined"_q) stamp = u"declined"_q;
			chunks.append(u"[%1 \u2192 %2]\n"_q.arg(stamp, target)
				+ indentBlock(body));
		} else if (role == u"exploration_start"_q) {
			// Marker shape: "<labelRunning>|<labelDone>|<toolKind>".
			// We use the running label as a section header.
			const auto bar = text.indexOf(u'|');
			const auto running = (bar >= 0) ? text.left(bar) : text;
			chunks.append(u"--- %1 ---"_q.arg(
				running.isEmpty() ? u"Exploring"_q : running));
		} else if (role == u"exploration_end"_q) {
			// Skip: the section closes when the next non-inner
			// entry shows up.
		} else if (role == u"system"_q) {
			chunks.append(u"[%1]"_q.arg(text));
		} else {
			chunks.append(text);
		}
	}
	return chunks.join(u"\n\n"_q);
}

void Sidebar::copyEntryWithSmartFormat(int logEntryIndex) {
	if (logEntryIndex < 0 || logEntryIndex >= _logEntries.size()) {
		return;
	}
	const auto &entry = _logEntries[logEntryIndex];
	// Assistant entries → bare reply text (no [Thought] / [grep]
	// prefixes wrapped around it — the user explicitly clicked on
	// THE response, they want THE response).
	//
	// Everything else (thought summaries, grep summaries, system
	// messages, etc.) → smart-formatted slice of `_displayLog` so
	// "Thought for X.Xs" and friends stamp the header even when the
	// UI shows the bubble collapsed.
	QString text;
	if (entry.role == u"assistant"_q) {
		text = entry.text;
	} else {
		const int dlIdx = displayLogIdxForLogEntry(logEntryIndex);
		text = (dlIdx >= 0)
			? smartFormatEntryRange(dlIdx, dlIdx)
			: entry.text;
	}
	if (auto *cb = QGuiApplication::clipboard()) {
		cb->setText(text);
	}
}

void Sidebar::forkChatFromEntry(int logEntryIndex) {
	// Fork shape: a brand-new chat whose persisted log is a verbatim
	// copy of the current chat truncated at and INCLUDING the
	// assistant entry the user clicked. The new chat is added to the
	// index, switched to, and saved to disk. Pending actions and
	// queued messages are NOT carried over — a fork is meant as a
	// clean branch from the AI's reply, not a parallel HITL track.
	if (logEntryIndex < 0
		|| logEntryIndex >= _logEntries.size()
		|| _logEntries[logEntryIndex].role != u"assistant"_q) {
		return;
	}
	if (isStreamingIntoEntry(logEntryIndex)) {
		// Defensive: the 3-dot button is hidden while streaming.
		return;
	}

	// Pool entries skip exploration markers and inner-thought/grep
	// rows, but `_displayLog` keeps them. Map the assistant's pool
	// ordinal to its `_displayLog` index by counting assistant
	// roles so we cut at the matching entry.
	int assistantOrdinal = -1;
	{
		int seen = 0;
		for (int i = 0; i <= logEntryIndex; ++i) {
			if (_logEntries[i].role == u"assistant"_q) {
				if (i == logEntryIndex) {
					assistantOrdinal = seen;
					break;
				}
				++seen;
			}
		}
	}
	if (assistantOrdinal < 0) return;

	int displayCutIdx = -1;
	{
		int seen = 0;
		for (int i = 0; i < _displayLog.size(); ++i) {
			if (_displayLog[i].first == u"assistant"_q) {
				if (seen == assistantOrdinal) {
					displayCutIdx = i;
					break;
				}
				++seen;
			}
		}
	}
	if (displayCutIdx < 0) return;

	int contextCutIdx = -1;
	{
		int seen = 0;
		for (int i = 0; i < _contextLog.size(); ++i) {
			if (_contextLog[i].first == u"assistant"_q) {
				if (seen == assistantOrdinal) {
					contextCutIdx = i;
					break;
				}
				++seen;
			}
		}
	}

	// Build the snapshots BEFORE we touch any chat-switching state
	// — `loadChat` triggers `saveCurrentChat` which would persist
	// the parent chat unmodified, then nukes the in-memory log.
	auto forkLog = _displayLog.mid(0, displayCutIdx + 1);
	auto forkContext = (contextCutIdx >= 0)
		? _contextLog.mid(0, contextCutIdx + 1)
		: _contextLog;

	QString parentName;
	for (const auto &m : _chatIndex) {
		if (m.id == _currentChatId) { parentName = m.name; break; }
	}
	const auto forkName = makeForkChatName(parentName);

	// `CreateChat` does the on-disk allocation (assigns a UUID and
	// writes an empty shell). We then overwrite that shell with the
	// fork snapshot before exposing the chat to the user.
	const auto forkId = ChatStorage::CreateChat(forkName);
	if (forkId.isEmpty()) return;

	ChatData fd;
	fd.id = forkId;
	fd.name = forkName;
	fd.createdAt = QDateTime::currentSecsSinceEpoch();
	fd.log = forkLog;
	fd.contextLog = forkContext;
	fd.lastJobStartIdx = qMin(_lastJobStartIdx, fd.contextLog.size());
	ChatStorage::SaveChat(fd);

	ChatMeta meta;
	meta.id = forkId;
	meta.name = forkName;
	meta.createdAt = fd.createdAt;
	meta.lastOpened = fd.createdAt;
	meta.pinned = false;
	meta.jobStatus = 0;
	_chatIndex.append(meta);
	std::sort(_chatIndex.begin(), _chatIndex.end(),
		[](const ChatMeta &a, const ChatMeta &b) {
			if (a.pinned != b.pinned) return a.pinned > b.pinned;
			return a.lastOpened > b.lastOpened;
		});
	ChatStorage::SaveIndex(_chatIndex);

	// Auto-switch into the new fork (per spec). `loadChat` saves the
	// parent chat first, so the parent's running state is untouched
	// — the fork lives as a clean branch and the parent stays
	// exactly as the user left it (still mid-stream / still idle /
	// whatever).
	loadChat(forkId);
}

void Sidebar::showAssistantBubbleMenu(
		int logEntryIndex,
		QPoint globalPos) {
	if (logEntryIndex < 0
		|| logEntryIndex >= _logEntries.size()
		|| _logEntries[logEntryIndex].role != u"assistant"_q) {
		return;
	}
	auto menu = base::make_unique_q<Ui::PopupMenu>(this);
	menu->addAction(u"Fork"_q, [this, logEntryIndex] {
		// Defer one tick so the menu has time to close cleanly
		// before the loadChat below tears down + rebuilds the pool.
		base::call_delayed(0, this, [this, logEntryIndex] {
			forkChatFromEntry(logEntryIndex);
		});
	});
	menu->addAction(u"Copy"_q, [this, logEntryIndex] {
		base::call_delayed(0, this, [this, logEntryIndex] {
			copyEntryWithSmartFormat(logEntryIndex);
		});
	});
	menu->popup(globalPos);
	menu.release();
}

// ═════════════════════ PANEL CONTEXT-MENU FORK ═════════════════════

void Sidebar::forkChatFromPanel(const QString &chatId) {
	if (chatId.isEmpty()) return;

	// Resolve the parent chat's display name from the index — falls
	// back to "Chat" if for some reason the row is gone (race with
	// delete). The fork name uses our suffix helper so two forks
	// from the same parent in one session don't collide.
	QString parentName = u"Chat"_q;
	for (const auto &m : _chatIndex) {
		if (m.id == chatId) { parentName = m.name; break; }
	}
	const auto forkName = makeForkChatName(parentName);

	// Decide which branch we're on:
	//   1) parent is the foreground chat AND streaming -> mirror.
	//   2) parent is a non-finished background job      -> mirror.
	//   3) anything else (idle, finished)               -> clean fork.
	const bool isForegroundStreaming = (chatId == _currentChatId)
		&& !_streamRequestId.isEmpty();
	std::shared_ptr<BackgroundJob> bgJob;
	if (!isForegroundStreaming) {
		auto bgIt = _backgroundJobs.find(chatId);
		if (bgIt != _backgroundJobs.end() && !bgIt.value()->finished) {
			bgJob = bgIt.value();
		}
	}

	// Persist the parent's current state to disk first so the
	// snapshot we take below is up-to-date. For the foreground we
	// call `saveCurrentChat`; for a background job the dispatcher
	// keeps disk in sync via `saveBackgroundJob`, so we're already
	// good on that side.
	if (chatId == _currentChatId) {
		saveCurrentChat();
	}

	// Build the snapshot. For mirrors we snapshot the parent's
	// in-memory state (which IS the truth-of-the-moment); for clean
	// forks we read the parent's persisted state from disk.
	ChatData fd;
	fd.id = ChatStorage::CreateChat(forkName);
	if (fd.id.isEmpty()) return;
	fd.name = forkName;
	fd.createdAt = QDateTime::currentSecsSinceEpoch();

	if (isForegroundStreaming) {
		fd.log = _displayLog;
		fd.contextLog = _contextLog;
		fd.lastJobStartIdx = qMin(_lastJobStartIdx, fd.contextLog.size());
	} else if (bgJob) {
		fd.log = bgJob->displayLog;
		fd.contextLog = bgJob->contextLog;
		fd.lastJobStartIdx = qMin(
			bgJob->lastJobStartIdx,
			fd.contextLog.size());
	} else {
		const auto src = ChatStorage::LoadChat(chatId);
		fd.log = src.log;
		fd.contextLog = src.contextLog;
		fd.lastJobStartIdx = src.lastJobStartIdx;
	}
	// Per spec: forks discard pending action / queued messages —
	// they're a clean branch, not a parallel HITL track.
	fd.pendingAction.reset();
	fd.queuedMessages.clear();
	ChatStorage::SaveChat(fd);

	// Add to the index so the panel rebuild sees the new row.
	ChatMeta meta;
	meta.id = fd.id;
	meta.name = forkName;
	meta.createdAt = fd.createdAt;
	meta.lastOpened = fd.createdAt;
	meta.pinned = false;
	meta.jobStatus = 0;
	_chatIndex.append(meta);
	std::sort(_chatIndex.begin(), _chatIndex.end(),
		[](const ChatMeta &a, const ChatMeta &b) {
			if (a.pinned != b.pinned) return a.pinned > b.pinned;
			return a.lastOpened > b.lastOpened;
		});
	ChatStorage::SaveIndex(_chatIndex);

	// Streaming branches: register a mirror BackgroundJob so the
	// dispatcher in `startChatRpcStream` fans events into the fork
	// alongside the parent. The mirror's `streamRequestId` stays
	// empty (it does NOT own the underlying RPC stream) so a stop
	// click in the mirror's chat doesn't accidentally cancel the
	// parent's stream.
	if (isForegroundStreaming || bgJob) {
		createMirrorJobForFork(fd.id, forkName, chatId, bgJob);
		_chatJobStatuses[fd.id] = ChatJobStatus::None;
	}

	rebuildPanelChatList(_panelSearchField
		? _panelSearchField->getLastText()
		: QString());
}

void Sidebar::createMirrorJobForFork(
		const QString &forkChatId,
		const QString &forkChatName,
		const QString &parentChatId,
		const std::shared_ptr<BackgroundJob> &parentJob) {
	auto job = std::make_shared<BackgroundJob>();
	job->sidebarChatId = forkChatId;
	job->chatDisplayName = forkChatName;
	// Mirror does NOT own the stream — leaving streamRequestId
	// empty makes its `done` handler skip the Cancel call (the
	// parent's stream completes on its own).
	job->streamRequestId = QString();
	job->isMirror = true;
	job->mirrorParentChatId = parentChatId;
	job->finished = false;

	if (parentJob) {
		// Cloning a backgrounded parent: copy every running-state
		// field so a `grep_done` arriving right after the fork
		// pops the right entry from the FIFO, etc.
		job->displayLog = parentJob->displayLog;
		job->contextLog = parentJob->contextLog;
		job->lastJobStartIdx = parentJob->lastJobStartIdx;
		job->streamingThought = parentJob->streamingThought;
		job->streamingResponse = parentJob->streamingResponse;
		job->activeGreps = parentJob->activeGreps;
		job->thoughtStartMs = parentJob->thoughtStartMs;
		job->actionShown = parentJob->actionShown;
		job->phase = parentJob->phase;
		// Don't copy `pendingAction` — forks shed pending HITL.
	} else {
		// Cloning the live foreground: read from sidebar state.
		job->displayLog = _displayLog;
		job->contextLog = _contextLog;
		job->lastJobStartIdx = _lastJobStartIdx;
		job->streamingThought = _streamingThoughtText;
		job->streamingResponse = _streamingResponseText;
		// _activeGreps holds widget pointers; map to (query, target).
		for (const auto &g : _activeGreps) {
			job->activeGreps.append({ g.query, g.target });
		}
		job->thoughtStartMs = _thoughtBlockStartMs;
		job->actionShown = _actionShownThisTurn;
		// Best-effort phase guess. The dispatcher will correct this
		// on the next event regardless.
		if (_streamingResponseBubble) job->phase = JobPhase::Drafting;
		else if (!_activeGreps.empty()) job->phase = JobPhase::Grepping;
		else if (_routingBubble) job->phase = JobPhase::Routing;
		else job->phase = JobPhase::Idle;
	}

	_backgroundJobs.insert(forkChatId, job);
	saveBackgroundJob(job);

	// Hook the parent's stream so events fan out into this mirror.
	auto &list = _streamMirrors[parentChatId];
	if (!list.contains(forkChatId)) list.append(forkChatId);
}

void Sidebar::dispatchToStreamMirrors(
		const QString &parentChatId,
		const QJsonObject &params) {
	auto it = _streamMirrors.find(parentChatId);
	if (it == _streamMirrors.end()) return;

	// Snapshot the list because the dispatched call may mutate
	// `_streamMirrors` (e.g. user unlinks the fork on receipt of an
	// event).
	const auto mirrors = it.value();
	for (const auto &mirrorId : mirrors) {
		if (mirrorId == _currentChatId) {
			// Mirror is the user-visible foreground chat. The sidebar
			// is rendering FROM this mirror's logs (reattached out
			// of `_backgroundJobs`), so route events to the
			// foreground path so the UI reacts live.
			processForegroundEvent(params);
		} else {
			// Off-screen mirror: same path as any other background
			// job, which already updates `displayLog`/`contextLog`
			// in place and writes to disk via `saveBackgroundJob`.
			processBackgroundEvent(mirrorId, params);
		}
	}

	// If `done` just landed, every mirror has flipped to
	// `finished = true` (foreground or background path both run the
	// `done` handler). Clean up the routing entry so we don't waste
	// a hash slot for the rest of the session, and drop the
	// foreground-is-mirror flag if the parent that just finished
	// was OUR parent — the chat the user is now looking at owns
	// its own state again (no more unlink path for stop / edit).
	//
	// For a foreground mirror, the parent's "done lambda" returns
	// early via `handleBackgroundFinished` (since sidebarUuid !=
	// _currentChatId) so it never resets _loading / the stop button.
	// We do that manually here, mirroring the post-stream cleanup
	// the foreground path normally runs.
	const auto type = params.value(u"type"_q).toString();
	if (type == u"done"_q) {
		_streamMirrors.remove(parentChatId);
		if (_foregroundIsMirror && _mirrorParentChatId == parentChatId) {
			_foregroundIsMirror = false;
			_mirrorParentChatId.clear();
			_loading = false;
			toggleStopMode(false);
			updateLayout();
		}
	}
}

void Sidebar::unlinkForegroundMirror() {
	if (!_foregroundIsMirror) return;
	const auto parent = _mirrorParentChatId;
	_foregroundIsMirror = false;
	_mirrorParentChatId.clear();
	if (!parent.isEmpty()) {
		auto it = _streamMirrors.find(parent);
		if (it != _streamMirrors.end()) {
			it.value().removeAll(_currentChatId);
			if (it.value().isEmpty()) {
				_streamMirrors.erase(it);
			}
		}
	}
}

QString Sidebar::resolveGrepTargetForDisplay(const QString &target) const {
	if (!_historyWidget || target.isEmpty()) {
		return target;
	}
	bool ok = false;
	const auto cid = target.toLongLong(&ok);
	if (!ok || cid <= 0) {
		return target;
	}
	const auto peerId = PeerId(PeerIdHelper(static_cast<BareId>(cid)));
	const auto session = &_historyWidget->controller()->session();
	if (const auto peer = session->data().peerLoaded(peerId)) {
		const auto uname = peer->username();
		if (!uname.isEmpty()) {
			return u"@"_q + uname;
		}
		const auto name = peer->name();
		if (!name.isEmpty()) {
			return name;
		}
	}
	return target;
}

void Sidebar::resolveActionDisplayName(const QString &targetChatName, uint64 targetChatId, QString &out) {
	out = targetChatName;
	if (targetChatId > 0 && _historyWidget) {
		const auto peerId = PeerId(PeerIdHelper(static_cast<BareId>(targetChatId)));
		const auto session = &_historyWidget->controller()->session();
		if (const auto peer = session->data().peerLoaded(peerId)) {
			const auto uname = peer->username();
			out = uname.isEmpty() ? peer->name() : (u"@"_q + uname);
		}
	}
	if (out.isEmpty()) {
		out = currentChatName();
	}
}

void Sidebar::createActionEntry(
		const QString &actionType,
		uint64 targetChatId,
		const QString &targetChatName,
		const QString &messageText,
		const QVector<ActionMessage> &messages) {
	auto displayName = QString();
	resolveActionDisplayName(targetChatName, targetChatId, displayName);

	const auto logText = displayName + u"\t"_q + messageText;
	appendToLog(u"action_pending"_q, logText);

	auto peerName = targetChatName;
	if (targetChatId > 0 && _historyWidget) {
		const auto peerId = PeerId(PeerIdHelper(static_cast<BareId>(targetChatId)));
		const auto session = &_historyWidget->controller()->session();
		if (const auto peer = session->data().peerLoaded(peerId)) {
			peerName = peer->name();
		}
	}
	const auto contextEntry = u"[proposed message to \"%1\" (chat_id=%2)]\n%3"_q
		.arg(peerName)
		.arg(targetChatId)
		.arg(messageText);
	for (int i = _contextLog.size() - 1; i >= 0; --i) {
		if (_contextLog[i].first == u"action_pending"_q) {
			_contextLog[i].second = contextEntry;
			break;
		}
	}

	PendingActionData pad;
	pad.actionType = actionType;
	pad.targetChatId = targetChatId;
	pad.targetChatName = targetChatName;
	pad.messageText = messageText;
	pad.resolvedDisplayName = displayName;

	auto data = ChatStorage::LoadChat(_currentChatId);
	data.log = _displayLog;
	data.contextLog = _contextLog;
	data.lastJobStartIdx = _lastJobStartIdx;
	data.pendingAction = pad;
	ChatStorage::SaveChat(data);

}

int Sidebar::findActionPendingIndex() const {
	for (int i = _logEntries.size() - 1; i >= 0; --i) {
		if (_logEntries[i].role == u"action_pending"_q) return i;
	}
	return -1;
}

void Sidebar::updateActionLogEntry(const QString &newRole) {
	int changedIdx = -1;
	for (int i = _logEntries.size() - 1; i >= 0; --i) {
		if (_logEntries[i].role == u"action_pending"_q) {
			_logEntries[i].role = newRole;
			const auto w = availableTextWidth();
			_logEntries[i].cachedHeight = measureEntryHeight(newRole, _logEntries[i].text, w);
			changedIdx = i;
			break;
		}
	}
	for (int i = _displayLog.size() - 1; i >= 0; --i) {
		if (_displayLog[i].first == u"action_pending"_q) {
			_displayLog[i].first = newRole;
			break;
		}
	}
	if (changedIdx >= 0) {
		for (auto &s : _aiPool) {
			if (s.boundIndex == changedIdx) {
				unbindAiSlot(s);
				break;
			}
		}
	}
	rebuildCumulativeY();
	updatePool();
}

void Sidebar::executePendingAction() {
	if (!_historyWidget) return;
	const auto pa = ChatStorage::LoadPendingAction(_currentChatId);
	if (!pa.has_value()) return;

	_chatJobStatuses[_currentChatId] = ChatJobStatus::None;
	updateBadge();

	updateActionLogEntry(u"action_sent"_q);
	{
		const auto contextEntry = u"[message sent to \"%1\" (chat_id=%2)]\n%3"_q
			.arg(pa->resolvedDisplayName.isEmpty() ? pa->targetChatName : pa->resolvedDisplayName)
			.arg(pa->targetChatId)
			.arg(pa->messageText);
		_contextLog.append({ u"action_sent"_q, contextEntry });
	}
	ChatStorage::ClearPendingAction(_currentChatId);
	saveCurrentChat();

	const auto action = *pa;

	if (action.actionType == u"send_message"_q) {
		auto chatId = static_cast<uint64>(action.targetChatId);
		auto chatName = action.targetChatName;
		const auto session = &_historyWidget->controller()->session();

		if (chatId == 0 && !chatName.isEmpty()) {
			const auto nameLower = chatName.toLower();
			const auto searchList = [&](const Dialogs::IndexedList *list) {
				for (const auto &row : list->all()) {
					const auto h = row->key().history();
					if (!h) continue;
					const auto p = h->peer.get();
					if (p->name().toLower().contains(nameLower)) {
						chatId = p->id.value;
						chatName = p->name();
						return true;
					}
				}
				return false;
			};
			if (!searchList(session->data().chatsList()->indexed())) {
				if (const auto folder = session->data().folderLoaded(Data::Folder::kId)) {
					searchList(folder->chatsList()->indexed());
				}
			}
		}
		if (chatId == 0) {
			chatId = currentChatId();
			if (chatName.isEmpty()) {
				chatName = currentChatName();
			}
		}
		LOG(("Mimicry: Sending message to chatId=%1 name=%2").arg(chatId).arg(chatName));
		Mimicry::Context::SendMessageToChat(
			not_null(session), chatId, chatName, action.messageText,
			[](bool ok, const QString &info) {
				if (!ok) {
					LOG(("Mimicry: Failed to send message: %1").arg(info));
				}
			});
	}

	_loading = true;
	toggleStopMode(true);
	appendThinkingBubble();
	sendChatRequestStream(u"ACTION_ACCEPTED"_q,
		[=](const QString &) {},
		[=](const QString &) {},
		[=] {});
}

void Sidebar::declinePendingAction() {
	if (findActionPendingIndex() < 0) return;

	_chatJobStatuses[_currentChatId] = ChatJobStatus::None;
	updateBadge();

	updateActionLogEntry(u"action_declined"_q);
	const auto pa = ChatStorage::LoadPendingAction(_currentChatId);
	_contextLog.append({ u"user"_q, u"ACTION_DECLINED"_q });
	ChatStorage::ClearPendingAction(_currentChatId);
	saveCurrentChat();

	_loading = true;
	toggleStopMode(true);
	appendThinkingBubble();
	sendChatRequestStream(u"ACTION_DECLINED"_q,
		[=](const QString &) {},
		[=](const QString &) {},
		[=] {});
}

void Sidebar::removeRoutingIndicator() {
	_routingTimer.cancel();
	if (_routingBubble) {
		_routingBubble->hide();
		_routingBubble->deleteLater();
		_routingBubble = nullptr;
		_routingLabel = nullptr;
		_logHeight = currentVisibleLogBottom();
	}
}

// ═══════════════════ EXPLORATION CONTAINER ═══════════════════
//
// Wraps a single think/review tool call and any grep widgets it
// issues mid-stream. Server emits exploration_start when the first
// mid-thought grep is queued and exploration_end after the loop is
// fully done. Between them, every new streaming-thought bubble and
// every new grep widget gets parented inside _explorationInner so
// they visually nest under one collapsible header.
//
// Inner items keep flowing through _displayLog/_contextLog the
// usual way (so a chat reload still has them as plain entries),
// but they do NOT register as _logEntries — pool virtualization is
// bypassed for everything inside an exploration. The wrapper
// itself is a non-pool child of _logInner whose height is updated
// manually from layoutExplorationContents().

QWidget *Sidebar::currentBubbleParent() {
	return (_explorationActive && _explorationInner)
		? static_cast<QWidget*>(_explorationInner.data())
		: static_cast<QWidget*>(_logInner);
}

int Sidebar::contentXForBubble(QWidget *parent) const {
	return (parent == _logInner)
		? const_cast<Sidebar*>(this)->contentLeftOffset()
		: 0;
}

int Sidebar::explorationInnerLeftPad() const {
	return qMax(8, int(width() * 0.025));
}

int Sidebar::textWidthForParent(QWidget *parent) const {
	const auto base = const_cast<Sidebar*>(this)->availableTextWidth();
	if (_explorationInner && parent == _explorationInner.data()) {
		return qMax(1, base - explorationInnerLeftPad());
	}
	return base;
}

int Sidebar::nextYForBubble() const {
	if (_explorationActive && _explorationInner) {
		// `_explorationInnerHeight` is the BOTTOM of the current
		// inner stack (no trailing pad baked in). The next item gets
		// a leading separator only when there's already content above
		// it; the very first item lands at y=0 so the wrapper hugs
		// its top header without a phantom gap.
		return (_explorationInnerHeight > 0)
			? (_explorationInnerHeight + kExplorationInnerSpacing)
			: 0;
	}
	return _logHeight + kMsgSpacing;
}

void Sidebar::bumpYForBubble(int newBottom) {
	if (_explorationActive && _explorationInner) {
		// `_explorationInnerHeight` tracks the bottom of the inner
		// stack with NO trailing pad — that way the wrapper's bubble
		// height (`headerH + 4 + _explorationInnerHeight`) ends right
		// under the last item instead of leaving a dead 12 px strip
		// that stacks with the outer pool spacing into a visible
		// double-pad below the wrapper.
		_explorationInnerHeight = qMax(_explorationInnerHeight, newBottom);
		layoutExplorationContents();
	} else {
		_logHeight = newBottom;
	}
}

int Sidebar::currentVisibleLogBottom() const {
	int h = _totalLogHeight;
	const int spacing = qMax(4, int(width() * 0.022));
	if (!_logInner) return h;
	const auto children = _logInner->children();
	for (auto *child : children) {
		auto *w = qobject_cast<QWidget*>(child);
		if (!w || !w->isVisible()) continue;
		if (w == _bottomSpacer || w == _measureBubble) continue;
		// Pool widgets are already accounted for in _totalLogHeight.
		bool isPoolWidget = false;
		for (const auto &s : _aiPool) {
			if (s.bubble == w) { isPoolWidget = true; break; }
		}
		if (!isPoolWidget) {
			for (const auto &s : _cardPool) {
				if (s.anchor == w) { isPoolWidget = true; break; }
			}
		}
		if (isPoolWidget) continue;
		// Skip transient indicators that are about to disappear;
		// their dedicated remove* method nulls the pointer before
		// calling us, but during the deleteLater window the widget
		// is still in the children list and would falsely inflate
		// the bottom. The remaining non-pool widgets we care about
		// are the persistent exploration wrapper, the streaming
		// thought / response bubbles, and any in-flight grep widget.
		if (w == _routingBubble) continue;
		if (w == _draftingBubble) continue;
		if (w == _thinkingBubble) continue;
		// Per-turn outer frames are themselves laid out FROM
		// `currentVisibleLogBottom`, so including them here would
		// create a feedback loop where the frame inflates its own
		// container the next pass. Their footer widgets are
		// children of the frame, so they're naturally skipped via
		// the parent check.
		bool isTurnFrame = false;
		for (const auto &t : _aiTurns) {
			if (t.frame.data() == w) { isTurnFrame = true; break; }
		}
		if (isTurnFrame) continue;
		h = qMax(h, w->y() + w->height() + spacing);
	}
	return h;
}

// ─────────────────── PER-TURN OUTER FRAME ──────────────────────
//
// One `AiTurn` per user message. The frame wraps every AI widget
// that turn produced; the footer row anchored to the frame's
// bottom-right hosts a "Responded in X.Xs" label and a 3-dot menu
// button. Frame border + footer widgets only become visible while
// the cursor is hovering somewhere inside the frame's geometry —
// `updateTurnHover` does the bookkeeping.
//
// Frames are `WA_TransparentForMouseEvents` (clicks travel through
// to inner content) and `lower()`-ed so they paint behind the
// bubbles. A transparent-for-mouse widget has its WHOLE subtree
// skipped during hit-testing, so the clickable 3-dot button cannot
// live inside the frame — it is parented to `_logInner` and raised,
// repositioned each layout from the frame's geometry. The inert
// "Responded in X.Xs" label stays a frame child.

void Sidebar::clearAiTurns() {
	for (auto &t : _aiTurns) {
		// footerTime is a frame child and dies with it; footerDots is
		// parented to `_logInner` (so it stays clickable — see
		// relayoutAiTurns) and must be dropped explicitly.
		if (t.footerDots) t.footerDots->deleteLater();
		if (t.frame) t.frame->deleteLater();
	}
	_aiTurns.clear();
	_turnHoverPollTimer.cancel();
}

int Sidebar::lastAssistantInTurn(int userIdx, int nextUserIdx) const {
	const int hi = (nextUserIdx < 0)
		? int(_logEntries.size()) - 1
		: (nextUserIdx - 1);
	for (int i = hi; i > userIdx; --i) {
		if (_logEntries[i].role == u"assistant"_q) return i;
	}
	return -1;
}

void Sidebar::relayoutAiTurns() {
	if (!_logInner) return;

	// Index every user entry in `_logEntries`. Each becomes one turn.
	QVector<int> userIdxs;
	userIdxs.reserve(_logEntries.size() / 4 + 1);
	for (int i = 0; i < _logEntries.size(); ++i) {
		if (_logEntries[i].role == u"user"_q) {
			userIdxs.append(i);
		}
	}

	// Grow / shrink the turn vector to match. Building a frame is
	// cheap; we don't pool because mutation is rare.
	while (int(_aiTurns.size()) < userIdxs.size()) {
		AiTurn t;
		t.userLogEntryIdx = userIdxs[int(_aiTurns.size())];
		t.startMs = QDateTime::currentMSecsSinceEpoch();
		// Reloaded turn: session timestamps are gone, so synthesise
		// start/end from the persisted "Responded in X.Xs" seconds (both
		// > 0 so the footer's visibility gate passes and elapsed reads right).
		{
			const auto it = _turnDurationSec.constFind(t.userLogEntryIdx);
			if (it != _turnDurationSec.constEnd()) {
				t.startMs = 1;
				t.endMs = 1 + qint64(it.value() * 1000.0);
			}
		}

		auto *frame = Ui::CreateChild<Ui::RpWidget>(_logInner);
		frame->setAttribute(Qt::WA_TransparentForMouseEvents, true);
		const auto idx = int(_aiTurns.size());
		frame->paintRequest() | rpl::on_next([this, frame, idx](QRect) {
			if (idx < 0 || idx >= int(_aiTurns.size())) return;
			if (!_aiTurns[idx].hovered) return;
			Painter p(frame);
			if (!p.isActive()) return;
			p.setRenderHint(QPainter::Antialiasing);
			auto border = st::windowFg->c;
			border.setAlphaF(0.22);
			p.setPen(QPen(border, 1.0));
			p.setBrush(Qt::NoBrush);
			const auto inset = 0.5;
			const auto r = st::mimicryInputBarRadius;
			p.drawRoundedRect(
				QRectF(frame->rect()).adjusted(
					inset, inset, -inset, -inset),
				r,
				r);
		}, frame->lifetime());
		t.frame = frame;

		t.footerTime = Ui::CreateChild<Ui::FlatLabel>(
			frame, QString(), st::mimicryLogSystem);
		t.footerTime->setAttribute(Qt::WA_TransparentForMouseEvents, true);
		t.footerTime->hide();

		t.footerDots = Ui::CreateChild<Ui::IconButton>(
			_logInner, st::mimicryBubbleThreeDots);
		t.footerDots->setObjectName(u"mimicryTurnFooterDots"_q);
		t.footerDots->hide();
		const auto turnSlot = idx;
		t.footerDots->setClickedCallback([this, turnSlot] {
			if (turnSlot < 0 || turnSlot >= int(_aiTurns.size())) return;
			auto &turn = _aiTurns[turnSlot];
			if (!turn.footerDots) return;
			const int nextU = (turnSlot + 1 < int(_aiTurns.size()))
				? _aiTurns[turnSlot + 1].userLogEntryIdx
				: -1;
			const int last = lastAssistantInTurn(
				turn.userLogEntryIdx, nextU);
			if (last < 0) return;
			const auto pos = turn.footerDots->mapToGlobal(QPoint(
				turn.footerDots->width(),
				turn.footerDots->height()));
			showAssistantBubbleMenu(last, pos);
		});

		_aiTurns.push_back(std::move(t));
	}
	while (int(_aiTurns.size()) > userIdxs.size()) {
		auto &back = _aiTurns.back();
		if (back.footerDots) back.footerDots->deleteLater();
		if (back.frame) back.frame->deleteLater();
		_aiTurns.pop_back();
	}

	// Refresh `userLogEntryIdx` in case entries shifted.
	for (int i = 0; i < userIdxs.size() && i < int(_aiTurns.size()); ++i) {
		_aiTurns[i].userLogEntryIdx = userIdxs[i];
	}

	// Full width, aligned with the user message card above it.
	const int x = kPadding;
	const int w = userMessageWidth();
	// Frame edge sits in the middle of the user→AI gap above and
	// below the AI content, so the wider `kUserToAiSpacing` gap
	// reads as "padding inside the response bubble" visually.
	const int frameInset = qMax(2, kUserToAiSpacing / 2);

	for (int i = 0; i < int(_aiTurns.size()); ++i) {
		auto &turn = _aiTurns[i];
		if (!turn.frame) continue;
		const int U = turn.userLogEntryIdx;
		if (U < 0 || U >= _cumulativeY.size()) {
			turn.frame->hide();
			continue;
		}
		const int userY = _cumulativeY[U];
		const int userH = (U < _logEntries.size())
			? _logEntries[U].cachedHeight
			: 0;
		const int frameTop = userY + userH + frameInset;

		// The frame wraps a turn that is EITHER actively streaming (so the
		// user can hover and watch the live timer) OR has a committed
		// response. A turn that fell back to an error (no assistant entry,
		// not loading) gets no frame — there's nothing to show, and this is
		// what stops it lingering as an empty box after a connection error.
		const bool activeLive = (i + 1 == int(_aiTurns.size())) && _loading;
		{
			const int turnNextU = (i + 1 < int(_aiTurns.size()))
				? _aiTurns[i + 1].userLogEntryIdx
				: -1;
			if (!activeLive && lastAssistantInTurn(U, turnNextU) < 0) {
				turn.frame->hide();
				if (turn.footerTime) turn.footerTime->hide();
				if (turn.footerDots) turn.footerDots->hide();
				continue;
			}
		}

		int frameBottom = frameTop;
		if (i + 1 < int(_aiTurns.size())) {
			const int nextU = _aiTurns[i + 1].userLogEntryIdx;
			if (nextU < _cumulativeY.size()) {
				frameBottom = _cumulativeY[nextU] - frameInset;
			}
		} else {
			// Last turn: hug the EXACT bottom of the content from the
			// cumulative layout — `_cumulativeY[last] + cachedHeight` — with
			// no trailing spacing, no bottom spacer, and no stale pool
			// geometry. (currentVisibleLogBottom carries _totalLogHeight's
			// trailing gap, which read as a tall empty box after a reopen.)
			int contentBottom = frameTop;
			const int lastEntry =
				qMin(_logEntries.size(), int(_cumulativeY.size())) - 1;
			if (lastEntry >= 0) {
				contentBottom = qMax(contentBottom,
					_cumulativeY[lastEntry] + _logEntries[lastEntry].cachedHeight);
			}
			// Finished exploration wrappers are real widgets, not log
			// entries, so add their actual bottom explicitly.
			for (const auto &fx : _finishedExplorations) {
				if (fx.bubble && fx.bubble->isVisible()) {
					contentBottom = qMax(contentBottom,
						fx.bubble->y() + fx.bubble->height());
				}
			}
			if (activeLive) {
				// The live turn's streaming bubbles / transient indicators
				// aren't committed log entries yet — fold them in.
				contentBottom = qMax(contentBottom, currentVisibleLogBottom());
				for (auto *cw : { static_cast<QWidget*>(_routingBubble),
						static_cast<QWidget*>(_draftingBubble),
						static_cast<QWidget*>(_thinkingBubble) }) {
					if (cw && cw->isVisible()) {
						contentBottom = qMax(contentBottom,
							cw->y() + cw->height());
					}
				}
			}
			// Reserve the footer row inside the frame, below the content.
			const int footH = qMax(
				turn.footerTime ? turn.footerTime->height() : 0,
				turn.footerDots ? turn.footerDots->height() : 0);
			frameBottom = contentBottom + footH + qMax(2, frameInset / 2);
		}

		// Footer time. Two states:
		//  • the live turn shows a stopwatch counting from when the message
		//    was SENT (_requestStartMs) — the real wall-clock the user is
		//    waiting, ticked live by the hover-poll while hovered;
		//  • a finished turn shows the frozen "Responded in X.Xs", from the
		//    persisted `responded` marker (also send→done) or, lacking one,
		//    the session start/end stamps.
		QString footerText;
		if (activeLive && _requestStartMs > 0) {
			const auto elapsed = (QDateTime::currentMSecsSinceEpoch()
				- _requestStartMs) / 1000.0;
			footerText = u"Responding %1s"_q
				.arg(QString::number(elapsed, 'f', 1));
		} else {
			double sec = -1.0;
			const auto durIt = _turnDurationSec.constFind(turn.userLogEntryIdx);
			if (durIt != _turnDurationSec.constEnd()) {
				sec = durIt.value();
			} else {
				// Session fallback: stamp endMs once the turn has ended.
				if (turn.endMs == 0) {
					const int nextU = (i + 1 < int(_aiTurns.size()))
						? _aiTurns[i + 1].userLogEntryIdx
						: -1;
					const bool isLast = (i + 1 == int(_aiTurns.size()));
					const int last = lastAssistantInTurn(
						turn.userLogEntryIdx, nextU);
					if ((!isLast || !_loading) && last >= 0) {
						turn.endMs = QDateTime::currentMSecsSinceEpoch();
						if (turn.startMs == 0 && _requestStartMs > 0) {
							turn.startMs = _requestStartMs;
						}
					}
				}
				if (turn.endMs > 0 && turn.startMs > 0) {
					sec = (turn.endMs - turn.startMs) / 1000.0;
				}
			}
			if (sec >= 0) {
				footerText = u"Responded in %1s"_q
					.arg(QString::number(sec, 'f', 1));
			}
		}
		if (turn.footerTime) {
			turn.footerTime->setText(footerText);
			turn.footerTime->resizeToNaturalWidth(w);
		}
		const bool hasTime = !footerText.isEmpty();

		const int frameH = qMax(0, frameBottom - frameTop);
		if (frameH <= 0) {
			turn.frame->resize(w, 1);
			turn.frame->moveToLeft(x, frameTop);
			turn.frame->raise();
			turn.frame->show();
			if (turn.footerTime) turn.footerTime->hide();
			if (turn.footerDots) turn.footerDots->hide();
			continue;
		}
		turn.frame->resize(w, frameH);
		turn.frame->moveToLeft(x, frameTop);
		turn.frame->raise();
		turn.frame->show();

		// Footer row anchored to bottom-right of the frame,
		// inset by `frameInset/2` on both axes so it doesn't sit
		// flush against the rounded corner.
		const int padInside = qMax(2, frameInset / 2);
		if (turn.footerDots) {
			const auto sz = turn.footerDots->size();
			turn.footerDots->move(
				x + w - sz.width() - padInside,
				frameTop + frameH - sz.height() - padInside);
			turn.footerDots->raise();
		}
		if (turn.footerTime) {
			const auto th = turn.footerTime->height();
			const auto dotsW = turn.footerDots
				? turn.footerDots->width()
				: 0;
			const auto labelW = qMax(0, w - padInside * 3 - dotsW);
			turn.footerTime->resize(labelW, th);
			turn.footerTime->move(
				w - dotsW - padInside * 2 - labelW,
				frameH - th - padInside);
			turn.footerTime->raise();
		}
		// Visibility tied strictly to hover — `updateTurnHover` is
		// the only writer to `turn.hovered`. The footer shows whenever
		// there's a time to display (live stopwatch or finished stamp).
		const bool show = turn.hovered && hasTime;
		if (turn.footerDots) turn.footerDots->setVisible(show && !activeLive);
		if (turn.footerTime) turn.footerTime->setVisible(show);
	}
}

void Sidebar::updateTurnHover(const QPoint &globalPos) {
	if (!_logInner || _aiTurns.empty()) return;
	const auto inLog = _logInner->mapFromGlobal(globalPos);
	const bool inSidebar = rect().contains(mapFromGlobal(globalPos))
		&& _logInner->rect().contains(inLog);
	bool anyHovered = false;
	bool changed = false;
	for (auto &turn : _aiTurns) {
		if (!turn.frame) continue;
		const bool nowHovered = inSidebar
			&& turn.frame->isVisible()
			&& turn.frame->geometry().contains(inLog);
		if (nowHovered) anyHovered = true;
		if (nowHovered != turn.hovered) {
			turn.hovered = nowHovered;
			turn.frame->update();
			changed = true;
		}
	}
	// Recompute footer text + visibility through relayout: on a hover change,
	// and on every poll tick while the live turn is hovered (so its
	// stopwatch ticks up). relayoutAiTurns is the single owner of the footer
	// text/visibility, so routing everything through it keeps the live and
	// finished states consistent.
	const bool liveHovered = _loading
		&& !_aiTurns.empty()
		&& _aiTurns.back().hovered;
	if (changed || liveHovered) {
		relayoutAiTurns();
	}
	// Start (or keep alive) the polling fallback while anything is
	// hovered; the timer self-stops once nothing is hovered any
	// more. This catches the "moved out without crossing another
	// mouse-tracking widget" case where no further MouseMove is
	// delivered to wake us up.
	if (anyHovered && !_turnHoverPollTimer.isActive()) {
		_turnHoverPollTimer.callEach(crl::time(80));
	}
}

// ─────────────── CROSS-LABEL CHARACTER SELECTION ──────────────
//
// Each `Ui::FlatLabel` inside the log keeps its own native
// `TextSelection`. The controllers below wire presses / moves at
// the sidebar level so a drag that starts in label A and ends in
// label B paints a proper "anchor → end-of-A | full B-rows | start
// → cursor in C" selection across labels. Single-label drags fall
// through to FlatLabel's native handler. Ctrl+C copies the
// concatenated text from every label whose selection is non-empty.

int Sidebar::displayLogIdxForLogEntry(int logEntryIdx) const {
	if (logEntryIdx < 0 || logEntryIdx >= _logEntries.size()) return -1;
	int entryNo = -1;
	int explorationDepth = 0;
	for (int j = 0; j < _displayLog.size(); ++j) {
		const auto &role = _displayLog[j].first;
		if (role == u"exploration_start"_q) {
			++explorationDepth;
			continue;
		}
		if (role == u"exploration_end"_q) {
			if (explorationDepth > 0) --explorationDepth;
			continue;
		}
		if (explorationDepth > 0) {
			// `thought` and `grep` inside an exploration go to the
			// wrapper's inner column, not into `_logEntries`. Skip
			// them for the parallel walk.
			continue;
		}
		++entryNo;
		if (entryNo == logEntryIdx) return j;
	}
	return -1;
}

QVector<Ui::FlatLabel*> Sidebar::collectVisibleSelectableLabels() const {
	QVector<Ui::FlatLabel*> result;
	if (!_logInner) return result;
	// WYSIWYG copy needs every visible chat-text FlatLabel — both
	// the selectable bodies (response, user card, expanded thought
	// content, grep) and the non-selectable click-to-toggle headers
	// ("Explored for X.Xs", "Thought for X.Xs", finished exploration
	// header). FlatLabel paints `_selection` regardless of its
	// `_selectable` flag, so we can drive the cross-label highlight
	// uniformly for both classes; click-to-toggle on the headers
	// keeps working because we still only ARM cross-label drag on
	// presses landing on selectable labels (see eventFilter).
	//
	// User cards are special: their `card` widget is parented to
	// the Sidebar itself (not `_logInner`) so that the floating
	// inline editor can stack above the scroll content cleanly.
	// We walk those subtrees explicitly via `_cardPool` so a drag
	// that crosses from the response bubble up into the card's
	// text picks them up — that was the "I can't move the copy
	// from the response bubble to the message card" complaint.
	//
	// Excluded subtrees:
	//   • `_aiTurns[i].frame` — the per-turn outer-frame footer
	//     hosts a "Responded in X.Xs" label and a 3-dot button; we
	//     don't want either reaching the clipboard.
	//   • Chrome labels by object name (action card mode toggle,
	//     turn-frame footer dots).
	QSet<QWidget*> blocked;
	for (const auto &turn : _aiTurns) {
		if (turn.frame) blocked.insert(turn.frame.data());
	}
	std::function<void(QWidget*)> walk = [&](QWidget *w) {
		if (!w) return;
		if (blocked.contains(w)) return;
		const auto kids = w->children();
		for (auto *child : kids) {
			auto *cw = qobject_cast<QWidget*>(child);
			if (!cw) continue;
			if (!cw->isVisible()) continue;
			if (auto *label = dynamic_cast<Ui::FlatLabel*>(cw)) {
				const auto name = label->objectName();
				if (name != u"mimicryModeLabel"_q
					&& name != u"mimicryTurnFooterDots"_q) {
					result.push_back(label);
				}
			}
			walk(cw);
		}
	};
	walk(_logInner);
	for (const auto &cs : _cardPool) {
		// A pinned card floats as a sticky header at the top of the
		// viewport; its clamped screen-Y would sort it between the
		// real selection endpoints and pull it into drags that never
		// aimed at it. Keep it out of the snapshot entirely.
		if (cs.stickyPinned) continue;
		if (cs.card && cs.card->isVisible()) walk(cs.card);
	}
	// `mapTo(_logInner, ...)` would assert here for the card-pool
	// labels because the cards are parented to the Sidebar itself,
	// not to `_logInner` — Qt requires the target to be an actual
	// ancestor. Round-tripping through global coordinates is the
	// safe alternative; it works for any two widgets in the same
	// top-level window.
	std::sort(result.begin(), result.end(),
		[this](Ui::FlatLabel *a, Ui::FlatLabel *b) {
			const auto ay = _logInner->mapFromGlobal(
				a->mapToGlobal(QPoint(0, 0)));
			const auto by = _logInner->mapFromGlobal(
				b->mapToGlobal(QPoint(0, 0)));
			if (ay.y() != by.y()) return ay.y() < by.y();
			return ay.x() < by.x();
		});
	return result;
}

Ui::FlatLabel *Sidebar::labelAt(const QPoint &globalPos) const {
	if (!_logInner) return nullptr;
	const auto inLogInner = _logInner->mapFromGlobal(globalPos);
	if (!_logInner->rect().contains(inLogInner)) return nullptr;
	if (auto *w = _logInner->childAt(inLogInner)) {
		auto *cur = w;
		while (cur && cur != _logInner) {
			if (auto *label = dynamic_cast<Ui::FlatLabel*>(cur)) {
				return label;
			}
			cur = cur->parentWidget();
		}
	}
	// User cards are parented to the Sidebar itself (so the inline
	// editor can float above scroll content); they're invisible to
	// `_logInner->childAt`. Probe each card's geometry in screen
	// coords as a fallback so the drag still tracks into them.
	for (const auto &cs : _cardPool) {
		if (!cs.card || !cs.card->isVisible()) continue;
		const auto cardTL = cs.card->mapToGlobal(QPoint(0, 0));
		const QRect cardR(cardTL, cs.card->size());
		if (!cardR.contains(globalPos)) continue;
		const auto inCard = cs.card->mapFromGlobal(globalPos);
		if (auto *w = cs.card->childAt(inCard)) {
			auto *cur = w;
			while (cur && cur != cs.card) {
				if (auto *label = dynamic_cast<Ui::FlatLabel*>(cur)) {
					return label;
				}
				cur = cur->parentWidget();
			}
		}
		if (cs.label && cs.label->isVisible()) return cs.label;
	}
	return nullptr;
}

int Sidebar::labelOrder(Ui::FlatLabel *label) const {
	for (int i = 0; i < _selVisibleLabels.size(); ++i) {
		if (_selVisibleLabels[i].data() == label) return i;
	}
	return -1;
}

bool Sidebar::hasCrossLabelSelection() const {
	if (!_selActive) return false;
	if (!_selPressAnchor.label || !_selCurrent.label) return false;
	for (const auto &lp : _selVisibleLabels) {
		if (!lp) continue;
		if (!lp->selection().empty()) return true;
	}
	return false;
}

void Sidebar::updateCrossLabelSelection() {
	if (!_selActive) return;
	auto *src = _selPressAnchor.label.data();
	auto *dst = _selCurrent.label.data();
	if (!src || !dst) return;

	const int srcIdx = labelOrder(src);
	const int dstIdx = labelOrder(dst);
	if (srcIdx < 0 || dstIdx < 0) return;

	// Clear every label in the snapshot first; we re-set the
	// participating ones below. This keeps stray highlights from
	// previous mouse positions out of the picture.
	for (const auto &lp : _selVisibleLabels) {
		if (lp) lp->setSelection(TextSelection{ 0, 0 });
	}

	if (srcIdx == dstIdx) {
		// Single-label drag: span between anchor.char and current.char.
		const uint16 from = uint16(qMin(_selPressAnchor.charIdx,
			_selCurrent.charIdx));
		const uint16 to = uint16(qMax(_selPressAnchor.charIdx,
			_selCurrent.charIdx));
		src->setSelection(TextSelection{ from, to });
		return;
	}

	const bool down = (srcIdx < dstIdx);
	const int loIdx = down ? srcIdx : dstIdx;
	const int hiIdx = down ? dstIdx : srcIdx;

	for (int i = loIdx; i <= hiIdx; ++i) {
		auto *l = _selVisibleLabels[i].data();
		if (!l) continue;
		const uint16 len = l->textLength();
		if (i == srcIdx) {
			const uint16 ch = uint16(_selPressAnchor.charIdx);
			l->setSelection(down
				? TextSelection{ ch, len }
				: TextSelection{ 0, ch });
		} else if (i == dstIdx) {
			const uint16 ch = uint16(_selCurrent.charIdx);
			l->setSelection(down
				? TextSelection{ 0, ch }
				: TextSelection{ ch, len });
		} else {
			l->setSelection(TextSelection{ 0, len });
		}
	}
}

void Sidebar::clearCrossLabelSelection() {
	for (const auto &lp : _selVisibleLabels) {
		if (!lp) continue;
		// Clear visible highlight AND make sure FlatLabel's own
		// drag-action machine is back at `NoDrag`. Without the
		// cancel, a label that was the press anchor would keep
		// reacting to passive mouse moves and re-paint its own
		// selection following the cursor.
		lp->setSelection(TextSelection{ 0, 0 });
		lp->cancelInternalDragAction();
	}
	// Also reset the press anchor explicitly — at the "armed but
	// below the drag threshold" stage we haven't snapshotted yet,
	// so the anchor wouldn't be in `_selVisibleLabels`.
	if (_selPressAnchor.label) {
		_selPressAnchor.label->cancelInternalDragAction();
	}
	_selVisibleLabels.clear();
	_selPressAnchor = LabelRef();
	_selCurrent = LabelRef();
	_selArmed = false;
	_selActive = false;
	if (_selAppFilterInstalled) {
		// Filter is permanently installed for hover tracking; just
		// drop the intent flag, do NOT remove (it would kill the
		// hover/leave path for everyone else).
		_selAppFilterInstalled = false;
	}
}

void Sidebar::copyCrossLabelSelectionToClipboard() {
	if (!hasCrossLabelSelection()) return;
	if (!_logInner) return;

	// WYSIWYG copy. The cross-label state machine has already
	// programmed every label in `_selVisibleLabels` (selectable AND
	// non-selectable click-to-toggle headers like "Explored for
	// X.Xs" / "Thought for X.Xs") with the matching `TextSelection`,
	// so the painted highlight on screen and the contents we pull
	// here are derived from the same source of truth. We just walk
	// the labels in document order, take their `textPart` of the
	// current selection, and concatenate. Hidden widgets — the
	// collapsed thought body, the wrapper inner column when
	// collapsed — are filtered out by `isVisible()` at collection
	// time, so they never reach the clipboard. That's the
	// "what you see is what you copy" guarantee.
	//
	// Minimum smart formatting: when the copy crosses widget
	// boundaries between user and AI content we add a single
	// `USER: ` / `AI: ` prefix at each transition. Single-widget
	// copies (drag inside the response body only, drag inside one
	// user card only) emit raw text with no prefixes — there's
	// nothing to disambiguate.

	const QSet<QWidget*> userCardLabels = [&] {
		QSet<QWidget*> s;
		for (const auto &cs : _cardPool) {
			if (cs.label) s.insert(cs.label);
		}
		return s;
	}();
	const auto isUserLabel = [&](Ui::FlatLabel *l) {
		return l && userCardLabels.contains(l);
	};

	struct Piece {
		QString text;
		bool isUser;
	};
	QVector<Piece> pieces;
	pieces.reserve(_selVisibleLabels.size());

	for (const auto &lp : _selVisibleLabels) {
		auto *l = lp.data();
		if (!l) continue;
		if (!l->isVisible()) continue;
		const auto sel = l->selection();
		QString text;
		if (!sel.empty()) {
			text = l->textPart(sel);
		}
		if (text.isEmpty()) continue;
		pieces.push_back({ text, isUserLabel(l) });
	}

	if (pieces.isEmpty()) return;

	bool anyUser = false, anyAi = false;
	for (const auto &p : pieces) {
		if (p.isUser) anyUser = true; else anyAi = true;
	}
	const bool addPrefixes = (anyUser && anyAi);

	QStringList lines;
	lines.reserve(pieces.size());
	bool first = true;
	bool prevUser = false;
	for (const auto &p : pieces) {
		if (addPrefixes && (first || p.isUser != prevUser)) {
			lines.append(
				(p.isUser ? u"USER: "_q : u"AI: "_q) + p.text);
		} else {
			lines.append(p.text);
		}
		prevUser = p.isUser;
		first = false;
	}

	if (auto *cb = QGuiApplication::clipboard()) {
		cb->setText(lines.join(u"\n"_q));
	}
}

bool Sidebar::flushStreamingResponseToPool() {
	if (!_streamingResponseBubble || _streamingResponseText.isEmpty()) {
		return false;
	}
	const QString text = _streamingResponseText;
	const int responseY = _streamingResponseBubble->y();

	_streamingResponseBubble->hide();
	_streamingResponseBubble->deleteLater();
	_streamingResponseBubble = nullptr;
	_streamingResponseLabel = nullptr;
	_streamingResponseText.clear();

	_displayLog.append({ u"assistant"_q, text });
	_contextLog.append({ u"assistant"_q, text });

	const auto w = availableTextWidth();
	const int spacing = qMax(4, int(width() * 0.022));
	const auto h = measureEntryHeight(u"assistant"_q, text, w);

	LogEntry entry;
	entry.role = u"assistant"_q;
	entry.text = text;
	entry.cachedHeight = h;
	_logEntries.append(entry);
	_cumulativeY.append(responseY);
	_totalLogHeight = qMax(_totalLogHeight, responseY + h + spacing);
	_logHeight = _totalLogHeight;

	updatePool();
	scheduleScrollToBottom(false);
	return true;
}

void Sidebar::startExploration(
		const QString &labelRunning,
		const QString &labelDone,
		const QString &toolKind,
		int slotY) {
	// If a previous exploration somehow didn't get an exploration_end
	// (server hiccup, error path), close it cleanly first so we never
	// have two wrappers fighting over thought/grep parenting. Pass false:
	// a held first grep must survive this — we're opening the wrapper
	// precisely to absorb it (see the absorb block below).
	closeActiveExplorationOnError(false);

	// Commit any in-flight communicate reply (the "On it…" status that
	// streamed just before this exploration) to the pool BEFORE we append
	// the exploration_start marker. Otherwise the marker lands in
	// `_displayLog` first and the reply, flushed on a later event, sorts
	// AFTER the whole wrapper — the "my status message jumped below the
	// exploration" bug. Flushing here pins the order: reply, then wrapper.
	flushStreamingResponseToPool();

	// Persist the start marker so chat reload / chat switch can
	// reconstruct the wrapper. The text encodes the data needed by
	// the replay path: the live label, the past-tense label and the
	// tool kind ("think" or "review"). Only the displayLog gets the
	// marker — contextLog stays clean (the wrapper is purely a UI
	// construct, not part of what the model sees).
	_displayLog.append({
		u"exploration_start"_q,
		(labelRunning.isEmpty() ? u"Exploring..."_q : labelRunning)
			+ u"|"_q
			+ (labelDone.isEmpty() ? u"Explored"_q : labelDone)
			+ u"|"_q
			+ toolKind });

	const auto savedScrollY = _scroll->scrollTop();
	const auto w = availableTextWidth();

	_explorationLabelRunning = labelRunning.isEmpty()
		? u"Exploring..."_q
		: labelRunning;
	_explorationLabelDone = labelDone.isEmpty()
		? u"Explored"_q
		: labelDone;
	_explorationToolKind = toolKind;
	_explorationStartMs = QDateTime::currentMSecsSinceEpoch();
	_explorationGreps = 0;
	_explorationInnerHeight = 0;
	_explorationExpanded = true;
	_explorationActive = true;

	// If a thought is already streaming when the wrapper opens we
	// migrate it inside so it's part of the exploration block from
	// the start. The wrapper anchors at the same Y the bubble was
	// occupying, so visually the bubble appears to gain a header
	// instead of jumping somewhere else. The migrated bubble is
	// reparented to _explorationInner and repositioned at (0, 0).
	// If a slotY was passed (i.e. the caller is replacing a thinking
	// dots indicator) we anchor the wrapper there instead of the
	// stale `_logHeight + kMsgSpacing` — that prevents the small
	// downward drift that happens when currentVisibleLogBottom skips
	// the thinking bubble and falls back to _totalLogHeight (which
	// already includes a trailing spacing of its own).
	int wrapperY = (slotY >= 0) ? slotY : (_logHeight + kMsgSpacing);
	int initialInnerHeight = 0;
	QPointer<Ui::RpWidget> migratedThought;
	if (_streamingThoughtBubble) {
		migratedThought = _streamingThoughtBubble;
		wrapperY = _streamingThoughtBubble->y();
		initialInnerHeight = _streamingThoughtBubble->height();
		// The wrapper is opening late: the server only emits
		// exploration_start once the thinker's FIRST mid-thought grep
		// appears, but this bubble has been streaming (and timing from
		// `_thoughtBlockStartMs`) since the thinker began — often many
		// seconds earlier. If we leave `_explorationStartMs` at "now"
		// the header reads "Explored for 1.0s" while the thought it
		// wraps already says "Thought for 12.2s". Backdate the wrapper's
		// clock to the migrated thought's start so the two spans agree.
		if (_thoughtBlockStartMs > 0) {
			_explorationStartMs = _thoughtBlockStartMs;
		}
	} else if (_pendingGrepBubble) {
		// Anchor the wrapper where the held first grep already sits, so it
		// gains a header in place rather than jumping.
		wrapperY = _pendingGrepBubble->y();
	}

	_explorationBubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
	// Header strip + chevron are clickable; the bubble itself is just
	// a frame holding the inner column. Body widgets inside the inner
	// column carry their own selectable / clickable behavior.
	_explorationBubble->installEventFilter(this);

	_explorationHeader = Ui::CreateChild<Ui::FlatLabel>(
		_explorationBubble.data(),
		_explorationLabelRunning + u" 0.0s"_q,
		st::mimicryLogThought);
	_explorationHeader->setCursor(Qt::PointingHandCursor);
	_explorationHeader->installEventFilter(this);
	_explorationHeader->show();

	_explorationChevron = Ui::CreateChild<Ui::IconButton>(
		_explorationBubble.data(), st::mimicryThoughtChevron);
	_explorationChevron->setIconOverride(
		&st::mimicryThoughtChevronExpanded,
		&st::mimicryThoughtChevronExpanded);
	_explorationChevron->installEventFilter(this);
	_explorationChevron->show();

	_explorationInner = Ui::CreateChild<Ui::RpWidget>(_explorationBubble.data());
	_explorationInner->show();

	_explorationBubble->resize(w, 1);
	_explorationBubble->moveToLeft(contentLeftOffset(), wrapperY);
	_explorationBubble->show();

	if (migratedThought) {
		migratedThought->setParent(_explorationInner.data());
		migratedThought->moveToLeft(0, 0);
		migratedThought->show();
		// The bubble was sized for _logInner's full text width; now
		// that it lives inside the narrower _explorationInner column
		// it has to shrink so its content doesn't paint past the
		// wrapper's right edge. layoutStreamingThoughtBubble reads
		// the new parent via textWidthForParent and re-lays header,
		// chevron and label at the inner width.
		layoutStreamingThoughtBubble();
		// Stack-bottom semantic (no trailing pad) — see bumpYForBubble.
		_explorationInnerHeight = migratedThought->height();
	}

	if (_pendingGrepBubble) {
		// Absorb the run's held first grep: reparent it into the wrapper,
		// stack it below anything already there, and commit its deferred log
		// entries now — after the exploration_start marker, so reload nests it.
		auto *g = _pendingGrepBubble.data();
		g->setParent(_explorationInner.data());
		const int gy = (_explorationInnerHeight > 0)
			? (_explorationInnerHeight + kExplorationInnerSpacing)
			: 0;
		g->moveToLeft(0, gy);
		g->show();
		_explorationInnerHeight = qMax(_explorationInnerHeight, gy + g->height());
		if (!_pendingGrepText.isEmpty()) {
			_displayLog.append({ u"grep"_q, _pendingGrepText });
			_contextLog.append({ u"grep"_q, _pendingGrepText });
		}
		_pendingGrepBubble = nullptr;
		_pendingGrepText.clear();
	}

	layoutExplorationContents();

	_explorationTimer.setCallback([this] { updateExplorationRunningHeader(); });
	_explorationTimer.callEach(150);

	_scroll->scrollToY(savedScrollY);
	crl::on_main(this, [=] { _scroll->scrollToY(savedScrollY); });
	updateMimicryThemeColors();
}

void Sidebar::updateExplorationRunningHeader() {
	if (!_explorationActive || !_explorationHeader) return;
	const auto elapsed = (QDateTime::currentMSecsSinceEpoch() - _explorationStartMs) / 1000.0;
	const auto secStr = QString::number(elapsed, 'f', 1);
	_explorationHeader->setText(_explorationLabelRunning + u" "_q + secStr + u"s"_q);
	layoutExplorationContents();
}

void Sidebar::endExploration(int /*durationMsFromServer*/) {
	if (!_explorationActive) return;
	_explorationTimer.cancel();
	_explorationActive = false;

	const auto elapsed = (QDateTime::currentMSecsSinceEpoch() - _explorationStartMs) / 1000.0;
	const auto secStr = QString::number(elapsed, 'f', 1);
	if (_explorationHeader) {
		_explorationHeader->setText(
			_explorationLabelDone + u" for "_q + secStr + u"s "_q);
	}

	// Persist the end marker. Together with the start marker that
	// `startExploration` appended, this lets `loadChat` reconstruct
	// the wrapper on chat reload / chat switch.
	const int displayLogEndIdx = _displayLog.size();
	_displayLog.append({ u"exploration_end"_q, secStr });
	// Walk back to the matching `exploration_start` so the wrapper
	// owns a contiguous `[start, end]` range in the persisted log.
	// (Nested explorations aren't a thing today, but we still walk
	// to be defensive.)
	int displayLogStartIdx = -1;
	{
		int depth = 0;
		for (int i = displayLogEndIdx - 1; i >= 0; --i) {
			const auto &role = _displayLog[i].first;
			if (role == u"exploration_end"_q) ++depth;
			else if (role == u"exploration_start"_q) {
				if (depth == 0) { displayLogStartIdx = i; break; }
				--depth;
			}
		}
	}

	// Default to collapsed once the exploration is done — keeps the
	// chat log tidy. The user can re-expand to inspect the inner
	// thought/grep history.
	_explorationExpanded = false;
	if (_explorationChevron) {
		_explorationChevron->setIconOverride(
			&st::mimicryThoughtChevronCollapsed,
			&st::mimicryThoughtChevronCollapsed);
	}
	layoutExplorationContents();

	// Hand the closed wrapper off to the finished-explorations
	// vector before nulling our live pointers. The bubble keeps
	// itself in `_logInner` (we never deleteLater() it); the entry
	// here is what the click filter consults to re-toggle the
	// expansion of an already-finished "Explored for X.Xs".
	if (_explorationBubble) {
		FinishedExploration fx;
		fx.bubble = _explorationBubble;
		fx.inner = _explorationInner;
		fx.header = _explorationHeader;
		fx.chevron = _explorationChevron;
		fx.innerHeight = _explorationInnerHeight;
		fx.expanded = false;
		fx.labelDone = _explorationLabelDone;
		fx.displayLogStartIdx = displayLogStartIdx;
		fx.displayLogEndIdx = displayLogEndIdx;
		_finishedExplorations.push_back(std::move(fx));
	}

	// Wrapper persists as a static child of _logInner. Subsequent
	// unrelated bubbles (next planner grep, next think with no greps,
	// the assistant response, etc.) resume the regular flow under it.
	// We drop our QPointer references so a fresh exploration_start
	// starts a brand-new wrapper rather than reusing this one.
	_explorationBubble = nullptr;
	_explorationHeader = nullptr;
	_explorationChevron = nullptr;
	_explorationInner = nullptr;
}

void Sidebar::commitPendingGrep() {
	// A run's first grep is held live (not pooled, not logged) until a 2nd
	// entry confirms a multi-entry run. If instead the run ends here (a real
	// break, n+m==1), promote that lone grep to a plain standalone log line —
	// same pool path as the grep_done else-branch.
	if (!_pendingGrepBubble) {
		return;
	}
	auto *grepBubble = _pendingGrepBubble.data();
	const QString finalText = _pendingGrepText;
	const int liveY = grepBubble->y();
	grepBubble->hide();
	grepBubble->deleteLater();
	_pendingGrepBubble = nullptr;
	_pendingGrepText.clear();
	if (finalText.isEmpty()) {
		// Grep never reported done (run broke mid-flight) — nothing to log.
		return;
	}
	_displayLog.append({ u"grep"_q, finalText });
	_contextLog.append({ u"grep"_q, finalText });
	const auto w = availableTextWidth();
	const int spacing = qMax(4, int(width() * 0.022));
	const auto h = measureEntryHeight(u"grep"_q, finalText, w);
	LogEntry le;
	le.role = u"grep"_q;
	le.text = finalText;
	le.cachedHeight = h;
	_logEntries.append(le);
	_cumulativeY.append(liveY);
	_totalLogHeight = qMax(_totalLogHeight, liveY + h + spacing);
	_logHeight = _totalLogHeight;
	updatePool();
}

void Sidebar::closeActiveExplorationOnError(bool commitPending) {
	// Every real break funnels through here, so this is also where a lone
	// held grep gets promoted to a standalone line. startExploration opts out
	// (commitPending=false): it needs the held grep alive to absorb it.
	if (commitPending) {
		commitPendingGrep();
	}
	if (_explorationActive) {
		endExploration(0);
	}
}

void Sidebar::toggleExplorationExpanded() {
	if (!_explorationBubble) return;
	const bool wasCollapsed = !_explorationExpanded;
	_explorationExpanded = !_explorationExpanded;
	if (_explorationChevron) {
		_explorationChevron->setIconOverride(
			_explorationExpanded
				? &st::mimicryThoughtChevronExpanded
				: &st::mimicryThoughtChevronCollapsed,
			_explorationExpanded
				? &st::mimicryThoughtChevronExpanded
				: &st::mimicryThoughtChevronCollapsed);
	}
	// Per user spec: re-expanding a wrapper resets every finished
	// inner thought back to collapsed (the streaming thought, if
	// any, keeps whatever state it had). Without this, a thought
	// the user manually expanded earlier stayed expanded across
	// wrapper toggles which the user explicitly called out as wrong.
	if (wasCollapsed && _explorationExpanded) {
		resetFinishedInnerThoughtsForWrapper(
			_explorationBubble.data(),
			_explorationInner.data(),
			&_explorationInnerHeight);
	}
	layoutExplorationContents();
}

void Sidebar::resetFinishedInnerThoughtsForWrapper(
		Ui::RpWidget *wrapperBubble,
		Ui::RpWidget *wrapperInner,
		int *wrapperInnerHeightPtr) {
	if (!wrapperBubble || !wrapperInner || !wrapperInnerHeightPtr) {
		return;
	}
	// Step 1: every FinishedInnerThought belonging to this wrapper
	// flips back to collapsed (chevron icon swap, hide content,
	// shrink bubble to header height). The streaming thought is
	// intentionally untouched — only inner-thought entries we
	// snapshotted into _finishedInnerThoughts are reset.
	for (auto &ft : _finishedInnerThoughts) {
		if (!ft.bubble) continue;
		if (ft.wrapperBubble.data() != wrapperBubble) continue;
		if (!ft.expanded) continue;
		ft.expanded = false;
		if (ft.chevron) {
			ft.chevron->setIconOverride(
				&st::mimicryThoughtChevronCollapsed,
				&st::mimicryThoughtChevronCollapsed);
		}
		layoutFinishedInnerThought(ft);
	}
	// Step 2: re-stack the inner column from the top with no
	// trailing pad. Children are sorted by their CURRENT y so the
	// original top-down ordering survives the relayout (the
	// streaming bubble, if present, is included alongside the
	// finished thoughts and grep widgets so it lands at the right
	// position).
	QVector<QWidget*> kids;
	for (auto *child : wrapperInner->children()) {
		auto *w = qobject_cast<QWidget*>(child);
		if (!w) continue;
		kids.append(w);
	}
	std::sort(kids.begin(), kids.end(), [](QWidget *a, QWidget *b) {
		return a->y() < b->y();
	});
	int stackBottom = 0;
	bool first = true;
	for (auto *w : kids) {
		const int placeY = first ? 0 : (stackBottom + kExplorationInnerSpacing);
		w->move(w->x(), placeY);
		stackBottom = placeY + w->height();
		first = false;
	}
	*wrapperInnerHeightPtr = stackBottom;
}

void Sidebar::layoutExplorationContents() {
	if (!_explorationBubble) return;
	const auto w = availableTextWidth();
	const auto chevronW = _explorationChevron ? _explorationChevron->width() : 0;
	if (_explorationHeader) {
		_explorationHeader->resizeToWidth(qMax(1, w - chevronW - 8));
		_explorationHeader->moveToLeft(0, 0);
	}
	const auto headerH = _explorationHeader ? _explorationHeader->height() : 0;
	if (_explorationChevron && _explorationHeader) {
		_explorationChevron->moveToLeft(
			_explorationHeader->naturalWidth() + 4,
			(headerH - _explorationChevron->height()) / 2 + 1);
	}

	// Re-stack the inner column from the children's CURRENT geometry on every
	// layout, and derive `_explorationInnerHeight` from that. The old
	// incremental counter drifted as run-spanning packed many thoughts+greps
	// into one wrapper (the random gaps/overlaps) and went stale while a 2nd+
	// thought streamed (the "stuck on first tokens" freeze — its grown height
	// was never reconciled). Deriving the stack fresh each pass is
	// self-correcting: a thought's growth and a collapse's shrink both land
	// immediately. stable_sort keeps insertion order for equal-Y ties.
	if (_explorationInner) {
		QVector<QWidget*> kids;
		for (auto *child : _explorationInner->children()) {
			if (auto *kw = qobject_cast<QWidget*>(child)) kids.append(kw);
		}
		std::stable_sort(kids.begin(), kids.end(),
			[](QWidget *a, QWidget *b) { return a->y() < b->y(); });
		int bottom = 0;
		bool first = true;
		for (auto *kw : kids) {
			const int placeY = first ? 0 : (bottom + kExplorationInnerSpacing);
			kw->move(kw->x(), placeY);
			bottom = placeY + kw->height();
			first = false;
		}
		_explorationInnerHeight = bottom;
	}

	// Indent the inner column so nested thought / grep widgets read
	// as visually contained by the wrapper. Inner widgets shrink to
	// `textWidthForParent(_explorationInner)` so they don't overflow
	// the wrapper's right edge.
	const int innerLeftPad = explorationInnerLeftPad();
	const int innerW = qMax(1, w - innerLeftPad);
	if (_explorationExpanded && _explorationInner) {
		_explorationInner->resize(innerW, qMax(0, _explorationInnerHeight));
		_explorationInner->moveToLeft(innerLeftPad, headerH + 4);
		_explorationInner->show();
		_explorationBubble->resize(w, headerH + 4 + qMax(0, _explorationInnerHeight));
	} else {
		if (_explorationInner) _explorationInner->hide();
		_explorationBubble->resize(w, headerH);
	}
	_logHeight = _explorationBubble->y() + _explorationBubble->height();
	recountSpacer();
}

void Sidebar::layoutFinishedExploration(FinishedExploration &fx, bool recount) {
	// Re-runs the same header/inner geometry that
	// `layoutExplorationContents` does for the live wrapper, but on
	// the snapshot pointers held in `fx`. Called when the user
	// toggles a closed wrapper so its bubble height (and downstream
	// log layout) matches the new expansion state.
	//
	// `recount` gates the trailing `recountSpacer()` (which fans out to the
	// heavy `relayoutAiTurns`). The live-resize path re-fits many wrappers
	// per frame and must pass false — otherwise it pays that O(entries +
	// children*turns) cost once PER wrapper PER frame, which is exactly the
	// drag/scroll lag that crept in. The settle-commit relayout re-runs it.
	if (!fx.bubble) return;
	const auto w = availableTextWidth();
	const auto chevronW = fx.chevron ? fx.chevron->width() : 0;
	if (fx.header) {
		fx.header->resizeToWidth(qMax(1, w - chevronW - 8));
		fx.header->moveToLeft(0, 0);
	}
	const auto headerH = fx.header ? fx.header->height() : 0;
	if (fx.chevron && fx.header) {
		fx.chevron->moveToLeft(
			fx.header->naturalWidth() + 4,
			(headerH - fx.chevron->height()) / 2 + 1);
	}

	const int innerLeftPad = explorationInnerLeftPad();
	const int innerW = qMax(1, w - innerLeftPad);
	if (fx.expanded && fx.inner) {
		fx.inner->resize(innerW, qMax(0, fx.innerHeight));
		fx.inner->moveToLeft(innerLeftPad, headerH + 4);
		fx.inner->show();
		fx.bubble->resize(w, headerH + 4 + qMax(0, fx.innerHeight));
	} else {
		if (fx.inner) fx.inner->hide();
		fx.bubble->resize(w, headerH);
	}
	// Don't touch `_logHeight` here — `flushStreamingResponseToPool`
	// and `currentVisibleLogBottom` already consider every visible
	// child of `_logInner`, and a re-toggle of an old wrapper inside
	// the log shouldn't dictate the placement of the next bubble
	// (which is still anchored to the actual visual bottom).
	if (recount) recountSpacer();
}

void Sidebar::toggleFinishedExploration(FinishedExploration &fx) {
	if (!fx.bubble) return;
	const bool wasCollapsed = !fx.expanded;
	fx.expanded = !fx.expanded;
	if (fx.chevron) {
		fx.chevron->setIconOverride(
			fx.expanded
				? &st::mimicryThoughtChevronExpanded
				: &st::mimicryThoughtChevronCollapsed,
			fx.expanded
				? &st::mimicryThoughtChevronExpanded
				: &st::mimicryThoughtChevronCollapsed);
	}

	// Re-expanding a closed wrapper resets every inner thought back
	// to collapsed (per user spec). The reset also re-stacks the
	// inner column so `fx.innerHeight` reflects the new compact
	// layout — that's important because the wrapper's bubble height
	// is computed from `fx.innerHeight` in `layoutFinishedExploration`
	// just below, and the outer-shift delta math depends on it.
	if (wasCollapsed && fx.expanded) {
		resetFinishedInnerThoughtsForWrapper(
			fx.bubble.data(),
			fx.inner.data(),
			&fx.innerHeight);
	}

	// Old wrapper grew/shrank — relayout it, then the entire log so
	// every bubble below it shifts to absorb the height delta.
	const int oldBottom = fx.bubble->y() + fx.bubble->height();
	layoutFinishedExploration(fx);
	const int newBottom = fx.bubble->y() + fx.bubble->height();
	const int delta = newBottom - oldBottom;
	if (delta != 0) {
		// Shift everything below by delta. updatePool() and the
		// pool-driven cumulative-Y rebuild handle the entries; we
		// also nudge any other live floating widgets (other finished
		// wrappers, the live exploration bubble, drafting / routing
		// indicators) by walking _logInner's children. Plain
		// QWidget::move keeps the existing X coordinate intact (RTL
		// mirroring was already baked in when the child was placed
		// originally with moveToLeft).
		for (auto *child : _logInner->children()) {
			auto *w = qobject_cast<QWidget*>(child);
			if (!w || w == fx.bubble.data()) continue;
			if (w->y() > oldBottom - 1) {
				w->move(w->x(), w->y() + delta);
			}
		}
		_totalLogHeight = qMax(0, _totalLogHeight + delta);
		_logHeight = currentVisibleLogBottom();
		// Repaint pool entries' cached positions too: cumulative Y
		// values that landed below oldBottom shift by delta.
		for (int i = 0; i < _cumulativeY.size(); ++i) {
			if (_cumulativeY[i] > oldBottom - 1) {
				_cumulativeY[i] += delta;
			}
		}
		updatePool();
	}
	recountSpacer();
}

void Sidebar::layoutFinishedInnerThought(FinishedInnerThought &ft) {
	// Mirrors layoutStreamingThoughtBubble but operates on the
	// snapshot pointers held in `ft`. Header + chevron sit on row 0,
	// content sits below (header height + 2 px). Bubble height shrinks
	// to header height when collapsed.
	if (!ft.bubble) return;
	const auto w = textWidthForParent(ft.bubble->parentWidget());
	const auto chevronW = ft.chevron ? ft.chevron->width() : 0;
	if (ft.header) {
		ft.header->resizeToWidth(qMax(1, w - chevronW - 8));
		ft.header->moveToLeft(0, 0);
	}
	const auto headerH = ft.header ? ft.header->height() : 0;
	if (ft.chevron && ft.header) {
		ft.chevron->moveToLeft(
			ft.header->naturalWidth() + 4,
			(headerH - ft.chevron->height()) / 2 + 1);
	}
	if (ft.content) {
		ft.content->resizeToWidth(w);
		ft.content->moveToLeft(0, headerH + 2);
		if (ft.expanded) {
			ft.content->show();
		} else {
			ft.content->hide();
		}
	}
	int totalH = headerH;
	if (ft.expanded && ft.content) {
		totalH += 2 + ft.content->height();
	}
	ft.bubble->resize(w, qMax(1, totalH));
}

void Sidebar::toggleFinishedInnerThought(FinishedInnerThought &ft) {
	if (!ft.bubble) return;

	// Resolve which wrapper owns this bubble — could be the live one
	// (still streaming inside) or any of the finished ones. We need
	// the wrapper's bubble + inner + the int* to its inner-height
	// counter so the height delta we're about to introduce shifts
	// siblings inside the right inner column AND propagates to the
	// right `_logInner` child.
	Ui::RpWidget *wrapperBubble = nullptr;
	Ui::RpWidget *wrapperInner = nullptr;
	int *wrapperInnerHeightPtr = nullptr;
	FinishedExploration *fx = nullptr;
	bool isLive = false;

	if (_explorationActive
		&& _explorationBubble
		&& ft.wrapperBubble.data() == _explorationBubble.data()) {
		wrapperBubble = _explorationBubble;
		wrapperInner = _explorationInner;
		wrapperInnerHeightPtr = &_explorationInnerHeight;
		isLive = true;
	} else {
		for (auto &candidate : _finishedExplorations) {
			if (candidate.bubble.data() == ft.wrapperBubble.data()) {
				fx = &candidate;
				wrapperBubble = candidate.bubble;
				wrapperInner = candidate.inner;
				wrapperInnerHeightPtr = &candidate.innerHeight;
				break;
			}
		}
	}

	if (!wrapperBubble || !wrapperInner || !wrapperInnerHeightPtr) {
		return;
	}

	const int innerOldH = ft.bubble->height();
	const int innerOldBottom = ft.bubble->y() + innerOldH;

	ft.expanded = !ft.expanded;
	if (ft.chevron) {
		ft.chevron->setIconOverride(
			ft.expanded
				? &st::mimicryThoughtChevronExpanded
				: &st::mimicryThoughtChevronCollapsed,
			ft.expanded
				? &st::mimicryThoughtChevronExpanded
				: &st::mimicryThoughtChevronCollapsed);
	}
	layoutFinishedInnerThought(ft);
	const int innerDelta = ft.bubble->height() - innerOldH;

	if (innerDelta != 0) {
		// Shift siblings below this thought inside the wrapper's
		// inner column. Plain `move()` keeps the inner-coord X intact.
		for (auto *child : wrapperInner->children()) {
			auto *w = qobject_cast<QWidget*>(child);
			if (!w || w == ft.bubble.data()) continue;
			if (w->y() > innerOldBottom - 1) {
				w->move(w->x(), w->y() + innerDelta);
			}
		}
		*wrapperInnerHeightPtr = qMax(0, *wrapperInnerHeightPtr + innerDelta);
	}

	// Re-layout the wrapper itself; its bubble height changes by the
	// inner delta when expanded, so `_logInner` widgets below need to
	// shift by that same outer delta to absorb the new wrapper size.
	const int outerOldBottom = wrapperBubble->y() + wrapperBubble->height();
	if (isLive) {
		layoutExplorationContents();
	} else if (fx) {
		layoutFinishedExploration(*fx);
	}
	const int outerNewBottom = wrapperBubble->y() + wrapperBubble->height();
	const int outerDelta = outerNewBottom - outerOldBottom;

	if (outerDelta != 0) {
		// Shift everything below the wrapper in `_logInner` by the
		// outer delta. updatePool() rebinds pool slots so cached
		// cumulative-Y values get the same treatment.
		for (auto *child : _logInner->children()) {
			auto *w = qobject_cast<QWidget*>(child);
			if (!w || w == wrapperBubble) continue;
			if (w->y() > outerOldBottom - 1) {
				w->move(w->x(), w->y() + outerDelta);
			}
		}
		_totalLogHeight = qMax(0, _totalLogHeight + outerDelta);
		_logHeight = currentVisibleLogBottom();
		for (int i = 0; i < _cumulativeY.size(); ++i) {
			if (_cumulativeY[i] > outerOldBottom - 1) {
				_cumulativeY[i] += outerDelta;
			}
		}
		updatePool();
	}
	recountSpacer();
}

void Sidebar::removeDraftingIndicator() {
	_draftingTimer.cancel();
	if (_draftingBubble) {
		_draftingBubble->hide();
		_draftingBubble->deleteLater();
		_draftingBubble = nullptr;
		_draftingLabel = nullptr;
		_logHeight = currentVisibleLogBottom();
	}
}

// ═══════════════════ EXPLORATION REPLAY ═══════════════════
//
// Live streaming builds the exploration wrapper through
// `startExploration` / `endExploration` driven by server events. On
// chat reload (or chat switch back to a chat that was already done)
// the wrapper has to be rebuilt from the persisted display log
// instead. The persisted log carries `exploration_start` and
// `exploration_end` markers (plus the regular `thought` / `grep`
// entries that fell between them), and `appendToLog` routes those
// through these helpers when seen.

void Sidebar::replayBuildWrapperStart(const QString &text) {
	// Marker text shape: "labelRunning|labelDone|toolKind".
	const auto parts = text.split(u'|');
	const auto labelRunning = parts.size() > 0 ? parts[0] : QString();
	const auto labelDone = parts.size() > 1 ? parts[1] : u"Explored"_q;
	const auto toolKind = parts.size() > 2 ? parts[2] : QString();

	const auto w = availableTextWidth();
	const int spacing = qMax(4, int(width() * 0.022));
	const int wrapperY = _logHeight + spacing;

	auto bubble = Ui::CreateChild<Ui::RpWidget>(_logInner);
	bubble->installEventFilter(this);

	auto header = Ui::CreateChild<Ui::FlatLabel>(
		bubble,
		// Header text starts as the past-tense form because by the
		// time we're replaying we know the exploration already ended.
		// `replayBuildWrapperEnd` will overwrite with the final
		// "Explored for X.Xs" text once it sees the matching marker.
		(labelDone.isEmpty() ? u"Explored"_q : labelDone),
		st::mimicryLogThought);
	header->setCursor(Qt::PointingHandCursor);
	header->installEventFilter(this);
	header->show();

	auto chevron = Ui::CreateChild<Ui::IconButton>(
		bubble, st::mimicryThoughtChevron);
	chevron->setIconOverride(
		&st::mimicryThoughtChevronCollapsed,
		&st::mimicryThoughtChevronCollapsed);
	chevron->installEventFilter(this);
	chevron->show();

	auto inner = Ui::CreateChild<Ui::RpWidget>(bubble);
	inner->show();

	bubble->resize(w, 1);
	bubble->moveToLeft(contentLeftOffset(), wrapperY);
	bubble->show();

	FinishedExploration fx;
	fx.bubble = bubble;
	fx.inner = inner;
	fx.header = header;
	fx.chevron = chevron;
	fx.innerHeight = 0;
	fx.expanded = false;
	fx.labelDone = labelDone.isEmpty() ? u"Explored"_q : labelDone;
	// Persisted log already contains the `exploration_start` marker
	// the caller appended just before invoking us — its index is
	// the one we just appended, i.e. `size() - 1`. The matching
	// `_end` is unknown until `replayBuildWrapperEnd` runs.
	fx.displayLogStartIdx = _displayLog.isEmpty()
		? -1
		: _displayLog.size() - 1;
	fx.displayLogEndIdx = -1;
	_finishedExplorations.push_back(std::move(fx));
	_replayActiveWrapperIdx = int(_finishedExplorations.size()) - 1;

	// labelRunning and toolKind are consumed only by the live
	// streaming flow (live header timer + grep-source matching);
	// once we're replaying a closed exploration neither matters.
	(void)labelRunning;
	(void)toolKind;

	layoutFinishedExploration(_finishedExplorations.back());
	_logHeight = bubble->y() + bubble->height();
}

void Sidebar::replayBuildWrapperEnd(const QString &text) {
	if (_replayActiveWrapperIdx < 0
		|| _replayActiveWrapperIdx >= int(_finishedExplorations.size())) {
		_replayActiveWrapperIdx = -1;
		return;
	}
	auto &fx = _finishedExplorations[_replayActiveWrapperIdx];
	if (fx.header) {
		fx.header->setText(
			fx.labelDone + u" for "_q + text + u"s "_q);
	}
	fx.expanded = false;
	if (fx.chevron) {
		fx.chevron->setIconOverride(
			&st::mimicryThoughtChevronCollapsed,
			&st::mimicryThoughtChevronCollapsed);
	}
	// `appendToLog` just pushed the matching `exploration_end` marker
	// into `_displayLog` immediately before calling us, so its index
	// is `size() - 1`. Pair it with the start index already stored.
	if (!_displayLog.isEmpty()) {
		fx.displayLogEndIdx = _displayLog.size() - 1;
	}
	layoutFinishedExploration(fx);
	if (fx.bubble) {
		_logHeight = fx.bubble->y() + fx.bubble->height();
	}
	_replayActiveWrapperIdx = -1;
}

void Sidebar::replayBuildInnerEntry(const QString &role, const QString &text) {
	if (_replayActiveWrapperIdx < 0
		|| _replayActiveWrapperIdx >= int(_finishedExplorations.size())) {
		return;
	}
	auto &fx = _finishedExplorations[_replayActiveWrapperIdx];
	if (!fx.inner || !fx.bubble) return;

	const auto innerW = textWidthForParent(fx.inner.data());

	if (role == u"thought"_q) {
		// Thought entries are stored as "X.X|content" (X.X = elapsed
		// seconds, content = body text). Build a collapsed bubble
		// with header + chevron + (hidden) content, register in
		// _finishedInnerThoughts so it can be re-expanded by click.
		auto thoughtText = text;
		auto secStr = QString();
		const auto pipeIdx = text.indexOf(u'|');
		if (pipeIdx > 0 && pipeIdx < 8) {
			const auto secPart = text.left(pipeIdx);
			bool ok = false;
			secPart.toDouble(&ok);
			if (ok) {
				secStr = secPart;
				thoughtText = text.mid(pipeIdx + 1);
			}
		}
		const auto headerText = secStr.isEmpty()
			? u"Thought "_q
			: u"Thought for "_q + secStr + u"s "_q;

		auto bubble = Ui::CreateChild<Ui::RpWidget>(fx.inner.data());
		bubble->installEventFilter(this);

		auto header = Ui::CreateChild<Ui::FlatLabel>(
			bubble, headerText, st::mimicryLogThought);
		header->setCursor(Qt::PointingHandCursor);
		header->installEventFilter(this);
		header->show();

		auto chevron = Ui::CreateChild<Ui::IconButton>(
			bubble, st::mimicryThoughtChevron);
		chevron->setIconOverride(
			&st::mimicryThoughtChevronCollapsed,
			&st::mimicryThoughtChevronCollapsed);
		chevron->installEventFilter(this);
		chevron->show();

		auto content = Ui::CreateChild<Ui::FlatLabel>(
			bubble, thoughtText, st::mimicryLogThought);
		content->setSelectable(true);
		content->installEventFilter(this);
		content->resizeToWidth(innerW);
		content->hide();

		// Leading separator only when there's already content in the
		// inner stack — matches the live `nextYForBubble` behaviour
		// so replayed wrappers and live wrappers share the same
		// trailing-pad-free shape.
		const int placeY = (fx.innerHeight > 0)
			? (fx.innerHeight + kExplorationInnerSpacing)
			: 0;
		bubble->moveToLeft(0, placeY);
		bubble->show();

		FinishedInnerThought ft;
		ft.bubble = bubble;
		ft.header = header;
		ft.content = content;
		ft.chevron = chevron;
		ft.wrapperBubble = fx.bubble;
		ft.expanded = false;
		// The thought entry was just appended to `_displayLog` from
		// `appendToLog`'s replay branch, so its index is the last
		// one. Stored so the sidebar drag-select can resolve a hit
		// on this bubble back to the right log entry.
		ft.displayLogIdx = _displayLog.isEmpty()
			? -1
			: _displayLog.size() - 1;
		_finishedInnerThoughts.push_back(ft);
		layoutFinishedInnerThought(_finishedInnerThoughts.back());

		fx.innerHeight = bubble->y() + bubble->height();
	} else if (role == u"grep"_q) {
		auto grepBubble = Ui::CreateChild<Ui::RpWidget>(fx.inner.data());
		grepBubble->installEventFilter(this);
		auto grepLabel = Ui::CreateChild<Ui::FlatLabel>(
			grepBubble, text, st::mimicryLogSystem);
		grepLabel->setSelectable(true);
		grepLabel->installEventFilter(this);
		grepLabel->resizeToWidth(innerW);
		grepLabel->moveToLeft(0, 0);
		grepLabel->show();
		grepBubble->resize(innerW, grepLabel->height());
		const int placeY = (fx.innerHeight > 0)
			? (fx.innerHeight + kExplorationInnerSpacing)
			: 0;
		grepBubble->moveToLeft(0, placeY);
		grepBubble->show();

		fx.innerHeight = grepBubble->y() + grepBubble->height();
	}

	// Wrapper is collapsed by default during replay, so the bubble
	// height stays at header-only (`layoutFinishedExploration` honours
	// fx.expanded). We still update fx.innerHeight so a future
	// expand-click renders the whole inner column at the right size.
	layoutFinishedExploration(fx);
}

// ═══════════════════ CHAT PERSISTENCE ═══════════════════

void Sidebar::saveCurrentChat() {
	if (_currentChatId.isEmpty()) return;

	// Don't overwrite a real on-disk conversation with an empty or
	// placeholder-only in-memory log. This prevents a race where the
	// constructor's deferred LoadChat hasn't populated _displayLog yet
	// and ~Sidebar() (or any save-before-load path) wipes the file.
	// The "New conversation started." entry is a UI placeholder, not a
	// real log entry — save semantics treat it as "no real content".
	const bool isPlaceholderOnly = (_displayLog.size() == 1
		&& _displayLog[0].first == u"system"_q
		&& _displayLog[0].second.startsWith(u"New conversation"_q));
	if (_displayLog.isEmpty() || isPlaceholderOnly) {
		return;
	}

	ChatData data;
	data.id = _currentChatId;

	for (auto &m : _chatIndex) {
		if (m.id == _currentChatId) {
			data.name = m.name;
			data.createdAt = m.createdAt;
			break;
		}
	}

	if (!_streamRequestId.isEmpty()) {
		// An agent turn is still in flight. Its partial output (greps,
		// thoughts, streamed text) lives in the server's resumable buffer and
		// is rebuilt by resumeForegroundJob() when this chat is reopened.
		// Persisting that partial output here too would double it after the
		// reattach — the reload renders it once, the replay again. So persist
		// only the committed history up to and including the user message that
		// opened this turn; resume rebuilds everything after it. If the job is
		// lost before reopen, the user sees a clean unanswered question rather
		// than a half-rendered turn.
		const auto lastUserIdx = [](const QVector<QPair<QString, QString>> &log) {
			for (int i = log.size(); i-- > 0;) {
				if (log[i].first == u"user"_q) return i;
			}
			return -1;
		};
		const auto dCut = lastUserIdx(_displayLog);
		const auto cCut = lastUserIdx(_contextLog);
		data.log = (dCut >= 0) ? _displayLog.mid(0, dCut + 1) : _displayLog;
		data.contextLog = (cCut >= 0) ? _contextLog.mid(0, cCut + 1) : _contextLog;
		data.lastJobStartIdx = data.contextLog.size();
	} else {
		data.log = _displayLog;
		data.contextLog = _contextLog;
		data.lastJobStartIdx = _lastJobStartIdx;
	}
	const auto existingData = ChatStorage::LoadChat(_currentChatId);
	data.pendingAction = existingData.pendingAction;
	data.queuedMessages = _messageQueue;
	data.inFlightRequestId = _streamRequestId;
	if (_ctxReal && _ctxLimit > 0) {
		auto usage = QJsonObject();
		usage[u"used"_q] = double(_ctxUsed);
		usage[u"limit"_q] = double(_ctxLimit);
		usage[u"breakdown"_q] = _ctxBreakdown;
		data.contextUsage = usage;
	}
	ChatStorage::SaveChat(data);
}

void Sidebar::loadChat(const QString &chatId) {
	if (chatId == _currentChatId) return;
	if (!_currentChatId.isEmpty()) {
		_chatDrafts[_currentChatId] = _input->getLastText();
	}
	// If the user navigates away from a mirror chat without stopping
	// it explicitly, the mirror itself stays linked (per spec — only
	// stop / edit / start-over UNLINK). We just drop the foreground-
	// is-mirror flag so the new chat starts with a clean slate; the
	// mirror entry survives in `_streamMirrors` and the dispatcher
	// keeps feeding its BackgroundJob.
	_foregroundIsMirror = false;
	_mirrorParentChatId.clear();

	saveCurrentChat();
	detachToBackground();

	_mimicryChatId++;
	_lastUserBubble = nullptr;
	_loading = false;
	toggleStopMode(false);
	clearLog();

	_currentChatId = chatId;

	for (auto &m : _chatIndex) {
		if (m.id == chatId) {
			m.lastOpened = QDateTime::currentSecsSinceEpoch();
			_chatNameLabel->setText(m.name);
			break;
		}
	}

	auto bgIt = _backgroundJobs.find(chatId);
	if (bgIt != _backgroundJobs.end()) {
		const auto jobFinished = bgIt.value()->finished;
		const auto jobHasPending = bgIt.value()->pendingAction.has_value();
		reattachFromBackground(bgIt.value());
		_backgroundJobs.erase(bgIt);
		if (jobFinished && jobHasPending && actionAutoMode()) {
			appendThinkingBubble();
			sendChatRequestStream(u"ACTION_AUTO_VERIFY"_q,
				[=](const QString &) {},
				[=](const QString &) {},
				[=] {});
		}
	} else {
		const auto data = ChatStorage::LoadChat(chatId);
		if (data.log.isEmpty()) {
			appendToLog(u"system"_q, u"New conversation started."_q);
		} else {
			for (const auto &p : data.log) {
				if (!p.second.isEmpty()) {
					appendToLog(p.first, p.second);
				}
			}
			// Replay safety: a persisted log may have an
			// `exploration_start` without a matching `exploration_end`
			// (e.g. chat was switched away mid-exploration before the
			// background path picked up the close event). Reset the
			// replay-active index so subsequent live events don't try
			// to route into a wrapper that's no longer current.
			_replayActiveWrapperIdx = -1;
			if (!data.contextLog.isEmpty()) {
				_contextLog = data.contextLog;
				_lastJobStartIdx = data.lastJobStartIdx;
			}
			// Settle the whole replayed log from _displayLog (the source of
			// truth) in one pass. The per-entry replay above places everything
			// incrementally and NEVER re-derives positions, so wrappers and pool
			// entries drift out of step (the reload mash-up — explorations and
			// communicates swapping) and the per-turn frames get sized from a
			// mid-replay state (the random/massive outer frame). rebuildCumulativeY
			// re-derives every position from _displayLog, interleaving wrappers
			// correctly; updatePool repositions the pool; recountSpacer re-lays
			// the turn frames at the final geometry.
			// Re-measure at the (now-correct) column width before deriving
			// positions — replay-time heights can be off if the width wasn't
			// settled yet, which left the per-turn frame too tall on reopen.
			remeasureAllEntries();
			updatePool();
			recountSpacer();
		}
		if (!data.contextUsage.isEmpty()) {
			// The last provider-reported usage survives chat switches and
			// restarts; the estimate is only for chats no job ran in yet.
			_ctxReal = true;
			_ctxUsed = qint64(data.contextUsage[u"used"_q].toDouble());
			_ctxBreakdown = data.contextUsage[u"breakdown"_q].toArray();
		} else {
			_ctxReal = false;
			_ctxBreakdown = QJsonArray();
		}
		refreshContextEstimate();
		_userWasAtBottom = true;
		scheduleScrollToBottom(true);
		if (data.pendingAction.has_value()) {
			_loading = true;
			toggleStopMode(true);
			if (actionAutoMode()) {
				appendThinkingBubble();
				sendChatRequestStream(u"ACTION_AUTO_VERIFY"_q,
					[=](const QString &) {},
					[=](const QString &) {},
					[=] {});
			}
		}
		if (!data.inFlightRequestId.isEmpty() && !_loading) {
			resumeForegroundJob(data.inFlightRequestId);
		}
	}
	_messageQueue = ChatStorage::LoadQueuedMessages(chatId);
	updateQueueLabel();
	if (!_loading && !_messageQueue.isEmpty()) {
		processQueue();
	}

	const auto draft = _chatDrafts.value(chatId);
	if (!draft.isEmpty()) {
		_input->setText(draft);
	} else {
		_input->clear();
	}
}

void Sidebar::requestChatName(const QString &firstMessage) {
	if (firstMessage.isEmpty()) return;
	if (_chatNamePending.contains(_currentChatId)) return;
	_chatNamePending.insert(_currentChatId);

	QJsonObject body;
	body[u"first_message"_q] = firstMessage;
	const auto chatId = _currentChatId;
	const auto acc = _accountId;
	const auto weak = QPointer<Sidebar>(this);
	Mimicry::Rpc::Call(u"chat.name"_q, body, [weak, chatId, acc](QJsonValue result, QString error) {
		if (weak) {
			weak->_chatNamePending.remove(chatId);
		}
		if (!error.isEmpty()) return;

		const auto name = result.toObject()[u"name"_q].toString();
		if (name.isEmpty() || name == u"New chat"_q) return;

		// The name may arrive after the user switched away (this sidebar gone,
		// ChatStorage rebound to another account). Persist it account-addressed
		// so it lands in the originating account's index regardless. If the
		// same sidebar+account is still live, update its in-memory index and
		// label too; otherwise the on-disk write is enough — the name shows
		// when that account is reopened.
		if (weak && weak->_accountId == acc) {
			for (auto &m : weak->_chatIndex) {
				if (m.id == chatId) {
					m.name = name;
					break;
				}
			}
			ChatStorage::SetAccount(acc);
			ChatStorage::SaveIndex(weak->_chatIndex);
			if (weak->_currentChatId == chatId) {
				weak->_chatNameLabel->setText(name);
			}
		} else {
			ChatStorage::RenameChatInAccount(acc, chatId, name);
		}
	});
}

// ═══════════════════ PANEL ═══════════════════

void Sidebar::restackPanelOverlayZOrder() {
	if (_panelVisible && _panelBackdrop) {
		_panelBackdrop->raise();
	} else {
		raise();
	}
}

void Sidebar::togglePanel() {
	if (_panelVisible) {
		hidePanel();
		return;
	}
	_panelVisible = true;

	auto *container = parentWidget();
	if (!container) container = this;

	if (!_panelBackdrop) {
		_panelBackdrop = Ui::CreateChild<Ui::RpWidget>(container);
		_panelBackdrop->paintRequest() | rpl::on_next([=](QRect) {
			Painter p(_panelBackdrop);
			p.fillRect(_panelBackdrop->rect(), QColor(0, 0, 0, 120));
		}, _panelBackdrop->lifetime());
		_panelBackdrop->events() | rpl::filter([](not_null<QEvent*> e) {
			return e->type() == QEvent::MouseButtonPress;
		}) | rpl::on_next([=](not_null<QEvent*>) {
			hidePanel();
		}, _panelBackdrop->lifetime());
	}

	if (!_chatPanel) {
		// Child of Sidebar so geometry tracks column resizes without manual mapTo/sync.
		_chatPanel = Ui::CreateChild<Ui::RpWidget>(this);
		_chatPanel->paintRequest() | rpl::on_next([=](QRect) {
			Painter p(_chatPanel);
			auto bg = st::windowBg->c;
			bg = bg.darker(130);
			p.fillRect(_chatPanel->rect(), bg);
			if (_panelSearchField && _panelSearchField->isVisible()) {
				p.setRenderHint(QPainter::Antialiasing);
				auto border = st::windowFg->c;
				border.setAlphaF(0.4);
				p.setPen(QPen(border, 1.0));
				p.setBrush(Qt::NoBrush);
				const auto r = _panelSearchField->geometry().adjusted(-2, -2, 2, 2);
				p.drawRoundedRect(r, 10, 10);
			}
		}, _chatPanel->lifetime());

		const auto pad = 12;
		const auto headerH = st::topBarHeight;

		auto *panelHeader = Ui::CreateChild<Ui::RpWidget>(_chatPanel);
		panelHeader->setGeometry(0, 0, 300, headerH);
		panelHeader->paintRequest() | rpl::on_next([=](QRect) {
			Painter p(panelHeader);
			p.fillRect(0, headerH - 1, panelHeader->width(), 1, st::shadowFg);
		}, panelHeader->lifetime());
		panelHeader->show();

		auto *panelTitle = Ui::CreateChild<Ui::FlatLabel>(
			panelHeader,
			kDebugMode ? u"mimicry [DEV]"_q : u"mimicry"_q,
			st::mimicryTitle);
		panelTitle->moveToLeft(pad, (headerH - panelTitle->height()) / 2);
		panelTitle->show();

		_panelPlusBtn = Ui::CreateChild<Ui::IconButton>(panelHeader, st::mimicryNewChatButton);
		_panelPlusBtn->setClickedCallback([=] {
			onNewChat();
			// A fresh chat means the user wants to type — drop the panel.
			hidePanel();
		});
		_panelPlusBtn->show();

		_panelSearchField = Ui::CreateChild<Ui::InputField>(
			_chatPanel, st::mimicryPanelSearchField, rpl::single(u"Search..."_q));
		_panelSearchField->setFocusPolicy(Qt::ClickFocus);
		_panelSearchField->installEventFilter(this);
		for (auto *child : _panelSearchField->children()) {
			child->installEventFilter(this);
		}
		_panelSearchField->changes() | rpl::on_next([=] {
			rebuildPanelChatList(_panelSearchField->getLastText());
		}, _panelSearchField->lifetime());

		_panelScroll = Ui::CreateChild<Ui::ScrollArea>(_chatPanel, st::defaultScrollArea);
		_panelInner = _panelScroll->setOwnedWidget(object_ptr<Ui::RpWidget>(_chatPanel));
		_panelInner->show();

		_panelScroll->scrolls() | rpl::on_next([=] {
			updatePanelPool();
		}, _panelScroll->lifetime());

		_tasksDivider = Ui::CreateChild<Ui::RpWidget>(_chatPanel);
		_tasksDivider->paintRequest() | rpl::on_next([=](QRect) {
			Painter p(_tasksDivider);
			auto divCol = st::windowFg->c;
			divCol.setAlphaF(0.15);
			p.fillRect(0, _tasksDivider->height() / 2, _tasksDivider->width(), 1, divCol);
		}, _tasksDivider->lifetime());
		_tasksDivider->show();

		_tasksScroll = Ui::CreateChild<Ui::ScrollArea>(_chatPanel, st::defaultScrollArea);
		_tasksInner = _tasksScroll->setOwnedWidget(object_ptr<Ui::RpWidget>(_chatPanel));
		_tasksInner->show();

		_panelVersionLabel = Ui::CreateChild<Ui::FlatLabel>(_chatPanel, QString(), st::mimicryLogSystem);
		_panelVersionLabel->show();
	}

	if (_panelSearchField) {
		_panelSearchField->setText(QString());
	}

	updatePanelGeometry();
	_panelBackdrop->show();
	_panelBackdrop->raise();
	if (_chatPanel) {
		_chatPanel->show();
		_chatPanel->raise();
	}

	rebuildPanelChatList();
	rebuildPanelJobsList();

	if (_panelSearchField) {
		_panelSearchField->setFocus();
	}
}

void Sidebar::hidePanel() {
	_panelVisible = false;
	_input->setFocus();
	if (_chatPanel) _chatPanel->hide();
	if (_panelBackdrop) _panelBackdrop->hide();
}

void Sidebar::updatePanelGeometry() {
	if (!_panelBackdrop || !_chatPanel) return;
	if (_panelGeometryUpdating) return;
	_panelGeometryUpdating = true;
	const auto guard = gsl::finally([&] { _panelGeometryUpdating = false; });

	auto *container = parentWidget();
	if (!container) return;
	const auto cw = container->width();
	const auto ch = container->height();
	const auto sidebarW = width();
	const auto sidebarH = height();

	if (sidebarW <= 0
		|| sidebarH <= 0
		|| sidebarW < kPanelCloseSidebarWidth
		|| !isVisible()) {
		_panelVisible = false;
		if (_input) _input->setFocus();
		if (_chatPanel) _chatPanel->hide();
		if (_panelBackdrop) _panelBackdrop->hide();
		return;
	}

	const auto maxPanelW = static_cast<int>(kMinWidth * 1.5);
	const auto panelW = std::min(maxPanelW, sidebarW);
	const auto panelX = sidebarW - panelW;
	const auto pad = 12;
	const auto headerH = st::topBarHeight;

	// Backdrop covers the full window EXCEPT the panel area.
	// Panel left edge in MainWidget coords = container width - panelW.
	_panelBackdrop->setGeometry(0, 0, cw - panelW, ch);

	_chatPanel->setGeometry(panelX, 0, panelW, sidebarH);

	for (auto *child : _chatPanel->children()) {
		if (auto *w = qobject_cast<Ui::RpWidget*>(child)) {
			if (w != static_cast<QWidget*>(_panelScroll)
				&& w != static_cast<QWidget*>(_panelSearchField)
				&& w != static_cast<QWidget*>(_tasksScroll)
				&& w != static_cast<QWidget*>(_tasksDivider)
				&& w != static_cast<QWidget*>(_panelVersionLabel)
				&& w->height() == static_cast<int>(st::topBarHeight)) {
				w->setGeometry(0, 0, panelW, headerH);
				break;
			}
		}
	}

	if (_panelPlusBtn) {
		_panelPlusBtn->moveToRight(4, (_panelPlusBtn->parentWidget()->height() - _panelPlusBtn->height()) / 2, panelW);
	}

	const auto searchY = headerH + pad;
	if (_panelSearchField) {
		_panelSearchField->move(pad, searchY);
		_panelSearchField->resize(panelW - pad * 2, _panelSearchField->height());
	}

	if (_panelScroll) {
		const auto scrollTop = searchY + (_panelSearchField ? _panelSearchField->height() : 30) + pad;

		auto versionText = u"mimicry\nclient version %1"_q.arg(
			QString::fromLatin1(kMimicryClientVersion)
			+ (Platform::IsWindows64Bit() ? u" x64"_q : QString()));
		const auto serverVer = Core::App().settings().mimicryServerVersion();
		if (!serverVer.isEmpty()) {
			versionText += u"\nserver version "_q + serverVer;
		}
		if (_panelVersionLabel) {
			_panelVersionLabel->setText(versionText);
			_panelVersionLabel->resizeToWidth(panelW - pad * 2);
		}
		const auto versionH = _panelVersionLabel ? (_panelVersionLabel->height() + pad) : 0;
		const auto dividerH = pad;
		const auto availableH = sidebarH - scrollTop - versionH;
		const auto chatsH = availableH * 3 / 4;
		const auto tasksH = availableH - chatsH - dividerH;

		_panelScroll->setGeometry(0, scrollTop, panelW, chatsH);
		_panelScroll->show();

		if (_tasksDivider) {
			_tasksDivider->setGeometry(pad, scrollTop + chatsH, panelW - pad * 2, dividerH);
			_tasksDivider->show();
		}
		if (_tasksScroll) {
			_tasksScroll->setGeometry(0, scrollTop + chatsH + dividerH, panelW, tasksH);
			_tasksScroll->show();
		}
		if (_panelVersionLabel) {
			_panelVersionLabel->moveToLeft(
				(panelW - _panelVersionLabel->width()) / 2,
				sidebarH - versionH + pad / 2);
		}
	}

	if (_panelVisible) {
		restackPanelOverlayZOrder();
		_chatPanel->raise();
		resizePanelRows();
	}
}

void Sidebar::startRenamingChat(const QString &chatId) {
	if (_panelRenameEditor) {
		return;
	}

	QString currentName;
	for (const auto &m : _chatIndex) {
		if (m.id == chatId) {
			currentName = m.name;
			break;
		}
	}

	const auto cid = chatId;
	const auto commitName = [=](const QString &newName) {
		if (!newName.isEmpty() && newName != currentName) {
			for (auto &m : _chatIndex) {
				if (m.id == cid) {
					m.name = newName;
					break;
				}
			}
			ChatStorage::SaveIndex(_chatIndex);
			if (_currentChatId == cid) {
				_chatNameLabel->setText(newName);
			}
		}
	};

	if (_panelVisible) {
		PanelRowSlot *targetSlot = nullptr;
		for (auto &s : _panelRowPool) {
			if (s.boundIndex < 0 || s.boundIndex >= _filteredChatIndices.size()) continue;
			const auto chatIdx = _filteredChatIndices[s.boundIndex];
			if (chatIdx >= 0 && chatIdx < _chatIndex.size() && _chatIndex[chatIdx].id == chatId) {
				targetSlot = &s;
				break;
			}
		}
		if (!targetSlot || !targetSlot->row) return;

		targetSlot->label->hide();
		const auto row = targetSlot->row;
		const auto label = targetSlot->label;
		const auto panelW = _chatPanel ? _chatPanel->width() : row->width();
		const auto editW = panelW * 3 / 4;

		auto *editField = Ui::CreateChild<Ui::InputField>(
			row, st::mimicryPanelSearchField, Ui::InputField::Mode::NoNewlines,
			rpl::single(QString()), currentName);
		editField->setGeometry(label->x() - 2, 0, editW, row->height());
		editField->setFixedHeight(row->height());
		const auto innerRaw = &*editField->rawTextEdit();
		innerRaw->setLineWrapMode(QTextEdit::NoWrap);
		innerRaw->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
		innerRaw->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
		innerRaw->setFixedHeight(row->height());
		editField->show();
		editField->setFocus();
		editField->selectAll();
		_panelRenameEditor = editField;

		const auto finished = std::make_shared<bool>(false);
		const auto panelFinish = [=] {
			if (*finished) return;
			*finished = true;
			_panelRenameEditor = nullptr;
			const auto newName = editField->getLastText().trimmed();
			if (_panelSearchField) {
				_panelSearchField->setFocus();
			}
			editField->deleteLater();
			label->show();
			commitName(newName);
			if (!newName.isEmpty() && newName != currentName) {
				label->setText(newName);
			}
			const auto panelW = _chatPanel ? _chatPanel->width() : row->width();
			label->resizeToNaturalWidth(panelW * 3 / 4 - label->x());
		};
		editField->submits() | rpl::on_next([=] { panelFinish(); }, editField->lifetime());
		editField->cancelled() | rpl::on_next([=] { panelFinish(); }, editField->lifetime());

		const auto innerEdit = &*editField->rawTextEdit();
		QObject::connect(qApp, &QApplication::focusChanged, editField, [=](QWidget*, QWidget *now) {
			if (*finished) return;
			if (!now) return;
			if (now != innerEdit && !editField->isAncestorOf(now)) {
				panelFinish();
			}
		});
	} else {
		const auto geo = _chatNameLabel->geometry();
		const auto editW = width() * 3 / 4;

		_chatNameLabel->hide();

		auto *editField = Ui::CreateChild<Ui::InputField>(
			_headerOverlay.data(), st::mimicryTitleEdit, Ui::InputField::Mode::NoNewlines,
			rpl::single(QString()), currentName);
		editField->setGeometry(geo.x(), geo.y(), editW, geo.height());
		editField->rawTextEdit()->setLineWrapMode(QTextEdit::NoWrap);
		editField->show();
		editField->setFocus();
		editField->selectAll();

		const auto finished = std::make_shared<bool>(false);
		const auto headerFinish = [=] {
			if (*finished) return;
			*finished = true;
			const auto newName = editField->getLastText().trimmed();
			_input->setFocus();
			editField->deleteLater();
			_chatNameLabel->show();
			commitName(newName);
		};
		editField->submits() | rpl::on_next([=] { headerFinish(); }, editField->lifetime());
		editField->cancelled() | rpl::on_next([=] { headerFinish(); }, editField->lifetime());

		const auto innerEdit = &*editField->rawTextEdit();
		QObject::connect(qApp, &QApplication::focusChanged, editField, [=](QWidget*, QWidget *now) {
			if (*finished) return;
			if (now != innerEdit && (!now || !editField->isAncestorOf(now))) {
				headerFinish();
			}
		});
	}
}

PanelRowSlot Sidebar::createPanelRowSlot() {
	PanelRowSlot s;
	s.row = Ui::CreateChild<Ui::RpWidget>(_panelInner);
	s.row->setCursor(Qt::PointingHandCursor);
	s.row->hide();

	s.label = Ui::CreateChild<Ui::FlatLabel>(s.row, QString(), st::mimicryPanelChatName);
	s.label->setAttribute(Qt::WA_TransparentForMouseEvents, true);
	s.label->show();
	return s;
}

void Sidebar::bindPanelRow(PanelRowSlot &slot, int filteredIdx) {
	if (filteredIdx < 0 || filteredIdx >= _filteredChatIndices.size()) return;
	const auto chatIdx = _filteredChatIndices[filteredIdx];
	if (chatIdx < 0 || chatIdx >= _chatIndex.size()) return;

	if (_panelRenameEditor && slot.row->isAncestorOf(_panelRenameEditor)) {
		return;
	}

	const auto &chat = _chatIndex[chatIdx];

	slot.bindLifetime.destroy();
	slot.boundIndex = filteredIdx;

	for (auto *child : slot.row->children()) {
		if (auto *w = qobject_cast<QWidget*>(child)) {
			if (w != slot.label) {
				w->deleteLater();
			}
		}
	}

	constexpr auto pad = 12;
	constexpr auto itemH = 34;
	constexpr auto pinBarW = 3;
	const auto panelW = _chatPanel ? _chatPanel->width() : kMinWidth;
	const auto pinned = chat.pinned;
	const auto isCurrent = (_currentChatId == chat.id);
	const auto labelLeft = pad + (pinned ? (pinBarW + 6) : 0);
	const auto labelW = panelW * 3 / 4 - labelLeft;
	const auto y = 4 + filteredIdx * 36;

	slot.label->setText(chat.name);
	slot.label->resizeToNaturalWidth(labelW);
	slot.label->moveToLeft(labelLeft, (itemH - slot.label->height()) / 2);

	slot.row->setGeometry(pad / 2, y, panelW - pad, itemH);

	const auto row = slot.row;

	const auto chatId = chat.id;
	row->paintRequest() | rpl::on_next([this, row, isCurrent, pinned, chatId](QRect) {
		const auto jobStatus = _chatJobStatuses.value(chatId, ChatJobStatus::None);
		Painter p(row);
		p.setRenderHint(QPainter::Antialiasing);
		if (isCurrent || row->underMouse()) {
			p.setBrush(st::windowBgOver);
			p.setPen(Qt::NoPen);
			p.drawRoundedRect(row->rect(), 8, 8);
		}
		if (pinned) {
			p.setBrush(st::windowActiveTextFg);
			p.setPen(Qt::NoPen);
			p.drawRoundedRect(6, 6, 3, 34 - 12, 1, 1);
		}
		const auto dotSz = st::mimicryPanelDotSize;
		const auto dotX = row->width() - 12 - dotSz;
		const auto dotY = (34 - dotSz) / 2;
		if (jobStatus != ChatJobStatus::None) {
			p.setPen(Qt::NoPen);
			p.setBrush(jobStatus == ChatJobStatus::Error
				? st::mimicryBadgeRedBg
				: jobStatus == ChatJobStatus::Hitl
					? st::mimicryBadgeYellowBg
					: st::mimicryBadgeGreenBg);
			p.drawEllipse(dotX, dotY, dotSz, dotSz);
		} else {
			p.setPen(QPen(st::mimicryBadgeOutline, 1.0));
			p.setBrush(Qt::NoBrush);
			p.drawEllipse(dotX, dotY, dotSz, dotSz);
		}
	}, slot.bindLifetime);

	row->events() | rpl::filter([](not_null<QEvent*> e) {
		return e->type() == QEvent::MouseButtonPress
			|| e->type() == QEvent::Enter
			|| e->type() == QEvent::Leave;
	}) | rpl::on_next([=](not_null<QEvent*> e) {
		if (e->type() == QEvent::Enter || e->type() == QEvent::Leave) {
			row->update();
			return;
		}
		const auto me = static_cast<QMouseEvent*>(e.get());
		if (me->button() == Qt::LeftButton) {
			loadChat(chatId);
			hidePanel();
		} else if (me->button() == Qt::RightButton) {
			_panelContextMenu = base::make_unique_q<Ui::PopupMenu>(this);
			_panelContextMenu->addAction(pinned ? u"Unpin"_q : u"Pin"_q, [=] {
				base::call_delayed(0, this, [=] {
					for (auto &m : _chatIndex) {
						if (m.id == chatId) {
							m.pinned = !m.pinned;
							break;
						}
					}
					std::sort(_chatIndex.begin(), _chatIndex.end(), [](const ChatMeta &a, const ChatMeta &b) {
						if (a.pinned != b.pinned) return a.pinned > b.pinned;
						return a.lastOpened > b.lastOpened;
					});
					ChatStorage::SaveIndex(_chatIndex);
					rebuildPanelChatList(_panelSearchField ? _panelSearchField->getLastText() : QString());
				});
			});
			_panelContextMenu->addAction(u"Rename"_q, [=] {
				base::call_delayed(0, this, [=] {
					startRenamingChat(chatId);
				});
			});
			_panelContextMenu->addAction(u"Fork"_q, [=] {
				base::call_delayed(0, this, [=] {
					forkChatFromPanel(chatId);
				});
			});
			_panelContextMenu->addAction(u"Delete"_q, [=] {
				base::call_delayed(0, this, [=] {
					ChatStorage::DeleteChat(chatId);
					_chatJobStatuses.remove(chatId);
					_chatIndex.erase(
						std::remove_if(_chatIndex.begin(), _chatIndex.end(),
							[&](const ChatMeta &m) { return m.id == chatId; }),
						_chatIndex.end());
					ChatStorage::SaveIndex(_chatIndex);
					if (_currentChatId == chatId) {
						if (!_chatIndex.isEmpty()) {
							loadChat(_chatIndex.first().id);
						} else {
							onNewChat();
						}
						_chatJobStatuses.remove(chatId);
					}
					updateBadge();
					rebuildPanelChatList(_panelSearchField ? _panelSearchField->getLastText() : QString());
				});
			});
			_panelContextMenu->popup(QCursor::pos());
		}
	}, slot.bindLifetime);

	slot.row->show();
}

void Sidebar::updatePanelPool() {
	if (!_panelScroll || !_panelInner || _filteredChatIndices.isEmpty()) {
		for (auto &s : _panelRowPool) {
			s.boundIndex = -1;
			if (s.row) s.row->hide();
		}
		return;
	}

	constexpr auto rowH = 36;
	const auto scrollTop = _panelScroll->scrollTop();
	const auto viewportH = _panelScroll->height();

	auto firstIdx = qMax(0, scrollTop / rowH - 2);
	auto lastIdx = qMin(_filteredChatIndices.size() - 1, (scrollTop + viewportH) / rowH + 2);

	const auto needed = lastIdx - firstIdx + 1;
	while (static_cast<int>(_panelRowPool.size()) < needed) {
		_panelRowPool.push_back(createPanelRowSlot());
	}

	for (auto &s : _panelRowPool) {
		if (s.boundIndex >= 0 && (s.boundIndex < firstIdx || s.boundIndex > lastIdx)) {
			s.boundIndex = -1;
			if (s.row) s.row->hide();
		}
	}

	for (int i = firstIdx; i <= lastIdx; ++i) {
		bool alreadyBound = false;
		for (const auto &s : _panelRowPool) {
			if (s.boundIndex == i) { alreadyBound = true; break; }
		}
		if (!alreadyBound) {
			for (auto &s : _panelRowPool) {
				if (s.boundIndex < 0) {
					bindPanelRow(s, i);
					break;
				}
			}
		}
	}
}

void Sidebar::rebuildPanelChatList(const QString &filter) {
	if (!_panelInner) return;

	std::sort(_chatIndex.begin(), _chatIndex.end(), [](const ChatMeta &a, const ChatMeta &b) {
		if (a.pinned != b.pinned) return a.pinned > b.pinned;
		return a.lastOpened > b.lastOpened;
	});

	const auto filterLower = filter.toLower();
	_filteredChatIndices.clear();
	for (int i = 0; i < _chatIndex.size(); ++i) {
		if (filterLower.isEmpty() || _chatIndex[i].name.toLower().contains(filterLower)) {
			_filteredChatIndices.append(i);
		}
	}

	for (auto &s : _panelRowPool) {
		s.boundIndex = -1;
		if (s.row) s.row->hide();
	}

	constexpr auto rowH = 36;
	const auto panelW = _chatPanel ? _chatPanel->width() : kMinWidth;
	const auto listH = 4 + _filteredChatIndices.size() * rowH;

	_panelInner->resize(panelW, qMax(listH, _panelScroll ? _panelScroll->height() : 300));
	updatePanelPool();
}

void Sidebar::rebuildPanelJobsList() {
	if (!_tasksInner) return;
	const auto panelW = _chatPanel ? _chatPanel->width() : kMinWidth;
	const auto h = _tasksScroll ? _tasksScroll->height() : 100;
	_tasksInner->resize(panelW, h);
}

void Sidebar::resizePanelRows() {
	const auto panelW = _chatPanel ? _chatPanel->width() : kMinWidth;
	constexpr auto pad = 12;
	constexpr auto itemH = 34;
	for (auto &s : _panelRowPool) {
		if (s.boundIndex < 0) continue;
		s.row->resize(panelW - pad, itemH);
		const auto labelLeft = s.label->x();
		s.label->resizeToNaturalWidth(panelW * 3 / 4 - labelLeft);

		if (_panelRenameEditor && s.row->isAncestorOf(_panelRenameEditor)) {
			const auto editW = panelW * 3 / 4;
			_panelRenameEditor->setGeometry(
				_panelRenameEditor->x(),
				0,
				editW,
				s.row->height());
		}
	}
	if (_panelInner) {
		_panelInner->resize(panelW, _panelInner->height());
	}
	if (_tasksInner) {
		_tasksInner->resize(panelW, _tasksInner->height());
	}
}

} // namespace Mimicry
