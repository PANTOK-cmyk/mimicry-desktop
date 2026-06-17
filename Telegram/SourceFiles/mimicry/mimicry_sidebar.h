/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#pragma once

#include "ui/rp_widget.h"
#include "base/object_ptr.h"
#include "base/flat_set.h"
#include <QHash>
#include <QVector>
#include <QStringList>
#include <QJsonObject>
#include <QJsonArray>
#include <optional>
#include <vector>
#include <memory>
#include "base/timer.h"
#include "mimicry/mimicry_error_banner.h"

QT_BEGIN_NAMESPACE
class QJsonObject;
QT_END_NAMESPACE

namespace Ui {
class FlatLabel;
class InputField;
class ScrollArea;
class IconButton;
class RoundButton;
class PopupMenu;
namespace Menu {
class Menu;
} // namespace Menu
} // namespace Ui

class History;
class HistoryWidget;

namespace Mimicry {

struct ChatMeta {
	QString id;
	QString name;
	qint64 createdAt = 0;
	qint64 lastOpened = 0;
	bool pinned = false;
	int jobStatus = 0;
};

class StickyPromptBox;
class CardWidget;

struct LogEntry {
	QString role;
	QString text;
	int cachedHeight = -1;
	bool expanded = false;
	int groupId = -1;
	bool isGroupHead = false;
};

struct PoolSlot {
	Ui::RpWidget *bubble = nullptr;
	Ui::FlatLabel *label = nullptr;
	Ui::FlatLabel *summary = nullptr;
	Ui::IconButton *chevron = nullptr;
	Ui::FlatLabel *content = nullptr;
	int boundIndex = -1;
	std::shared_ptr<bool> _isActionFlag;
	// Drives the hover-only thin border around finished assistant
	// bubbles (Step 5). Set on Enter, cleared on Leave; the bubble's
	// paintRequest reads it. shared_ptr so the painter capture stays
	// valid even if the slot is rebound underneath it.
	std::shared_ptr<bool> _isHoveredFlag;
	std::shared_ptr<bool> _isAssistantFlag;
	// 3-dot menu button on the right edge of a finished assistant
	// bubble. Hidden until hovered. Only assistant entries get one.
	Ui::IconButton *threeDotBtn = nullptr;

	Ui::FlatLabel *modeLabel = nullptr;
	Ui::IconButton *modeArrow = nullptr;
	Ui::RpWidget *acceptBtn = nullptr;
	Ui::RpWidget *declineBtn = nullptr;
};

struct CardSlot {
	Ui::RpWidget *anchor = nullptr;
	CardWidget *card = nullptr;
	Ui::FlatLabel *label = nullptr;
	std::shared_ptr<bool> isTruncated;
	int boundIndex = -1;

	// True while this card is acting as the floating "sticky header"
	// pinned to the top of the viewport (its natural in-flow position
	// scrolled above the ceiling, so `updateCardPositions` clamped it
	// down to stay visible). A pinned card is a header preview, not a
	// live selection target: its clamped screen-Y would otherwise sort
	// it *between* the real cross-label selection endpoints and pull it
	// into drags that never aimed at it, so the selection snapshot
	// skips pinned cards entirely. Recomputed every `updateCardPositions`.
	bool stickyPinned = false;

	// Hover-only "start over from this message" arrow. Lazily created
	// in `bindCardSlot` because most cards never need it; only the
	// hovered card paints the arrow strip on its right edge. Click
	// triggers the same destructive-commit confirmation modal as a
	// committed inline edit, then calls `resendFromCard(idx, sameText)`
	// to regenerate from this point.
	Ui::IconButton *startOverBtn = nullptr;

	// Stop button on the right edge of the last user card while a
	// turn is in flight. A permanent per-slot child created once in
	// `createCardSlot`; its visibility is driven solely by
	// `updateCardStopButton`, so it can never be orphaned onto a
	// recycled card the way an imperatively created/destroyed child
	// could (that bug put a stop button on every message).
	Ui::IconButton *cardStopBtn = nullptr;

	// Step 7 click-vs-drag scaffolding. The card is an
	// AbstractButton whose `clicks()` signal fires on every
	// press+release inside its bounds — including the case where
	// the user pressed, held, and dragged across siblings to start
	// a selection. We track the press position here and let the
	// eventFilter set `_pressWasDrag` once the cursor leaves the
	// `QApplication::startDragDistance()` neighbourhood, then the
	// `clicks()` handler in `createCardSlot` checks the flag and
	// suppresses `openInlineEditor` so the drag doesn't accidentally
	// open the editor over the user's selection.
	QPoint _pressGlobal;
	bool _pressArmed = false;
	bool _pressWasDrag = false;
};

struct PanelRowSlot {
	Ui::RpWidget *row = nullptr;
	Ui::FlatLabel *label = nullptr;
	int boundIndex = -1;
	rpl::lifetime bindLifetime;
};

enum class ChatJobStatus { None, Done, Hitl, Error };

class Sidebar final : public Ui::RpWidget {
public:
	Sidebar(QWidget *parent, HistoryWidget *historyWidget);
	~Sidebar();

	static constexpr int kDefaultWidth = 220;
	static constexpr int kMinWidth = 360;
	static constexpr int kMaxWidth = 640;
	static constexpr auto kMimicryClientVersion = "0.31a";

	static void RefreshAutoModeLabels();

	void onGenerate();

	// Ensures dimming/backdrop sits above dialogs/history (see MainWidget::orderWidgets).
	void restackPanelOverlayZOrder();

private:
	void setupUI();
	void resizeEvent(QResizeEvent *e) override;
	void paintEvent(QPaintEvent *e) override;
	void mousePressEvent(QMouseEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void keyPressEvent(QKeyEvent *e) override;
	void wheelEvent(QWheelEvent *e) override;
	bool eventFilter(QObject *obj, QEvent *event) override;
	// `RpWidget::leaveEvent` is `final`. We watch Leave events via
	// the `events()` rpl producer instead (wired in setupUI), and
	// route them to `clearAllTurnHover` below as a defensive net.
	void clearAllTurnHover();
	void updateLayout();

	void onSend();
	void sendRequest(const QString &message);
	void processQueue();
	void persistQueueToDisk();
	void toggleStopMode(bool isStopping);
	void resumeForegroundJob(const QString &requestId);
	void reseatStreamingTail();
	void sendChatRequestStream(const QString &message,
		Fn<void(const QString &)> onThought,
		Fn<void(const QString &)> onResponse,
		Fn<void()> onError,
		bool addToLog = true);
	void startChatRpcStream(
		const QJsonObject &body,
		Fn<void(const QString &)> onResponse,
		Fn<void()> onError);
	void onNewChat();
	void showModelMenu();
	void showModelEditMenu();
	void closeModelMenus();
	void refreshOverlayRows();
	void showUsagePanel();
	void closeUsagePanel();
	void showRingTip();
	void hideRingTip();
	void refreshContextEstimate();
	void fillChatContext(QJsonObject &body);
	void scheduleContextPreview();
	void requestContextPreview();
	[[nodiscard]] qint64 baseSystemTokens() const;
	[[nodiscard]] qint64 basePerceptionTokens() const;
	[[nodiscard]] qint64 estimateContextTokens() const;
	[[nodiscard]] qint64 limitForCurrentModel() const;
	[[nodiscard]] QJsonObject metaForModel(const QString &id) const;
	[[nodiscard]] QJsonObject prefsForModel(const QString &id) const;
	void saveModelPref(const QString &id, const QString &key, const QString &value);
	void updateContextMeter(qint64 used, qint64 limit);
	void clearLog();
	void appendToLog(const QString &role, const QString &text);
	void truncateLogFromBubble(not_null<QWidget*> bubble, const QString &originalText, const QString &newText);
	void appendThinkingBubble();
	void removeThinkingBubble();

	// Stop-while-still-planning helpers. `nothingGeneratedSinceLastUser`
	// returns true when the most recent user entry has not been
	// followed by any AI output (no thoughts, grep, response, action,
	// exploration). `restoreLastUserMessageToInput` rolls the last user
	// entry off the logs / pool / displayLog and pushes its text into
	// the input field, overwriting any current draft. The Send-as-Stop
	// click handler calls these together so a stop pressed before any
	// AI work happened cleanly returns the user to the typing state
	// instead of leaving an "empty turn" stuck on disk.
	[[nodiscard]] bool nothingGeneratedSinceLastUser() const;
	void restoreLastUserMessageToInput();
	void createStreamingBubble(bool isThought);
	void createCollapsibleThoughtRow(double elapsedSeconds);
	int finalizeStreamingThought();
	void updateMimicryThemeColors();
	int availableTextWidth();
	int userMessageWidth();
	int contentLeftOffset();
	void relayoutLog(bool scrollToBottom = false);
	void resizeAllLogContent();
	int computeContentBottom();
	void recountSpacer();
	void scheduleScrollToBottom(bool forceScroll = false);
	void performScrollToBottom(bool forceScroll = false);
	void updateCardsPhysics();

	// Widget pool virtualization
	int measureEntryHeight(const QString &role, const QString &text, int width, bool expanded = false);
	void rebuildCumulativeY();
	int findFirstVisible(int scrollTop);
	void ensurePoolCapacity(int aiNeeded, int cardNeeded);
	PoolSlot createPoolSlot();
	CardSlot createCardSlot();
	void bindAiSlot(PoolSlot &slot, int index);
	void repositionAiSlot(PoolSlot &slot, int index);
	void layoutActionCard(PoolSlot &slot, int index);
	void unbindAiSlot(PoolSlot &slot);
	void bindCardSlot(CardSlot &slot, int index);
	void repositionCardSlot(CardSlot &slot, int index);
	void unbindCardSlot(CardSlot &slot);
	void updateCardStopButton(CardSlot &slot);
	void updatePool();
	void updateCardPositions();
	void resizeVisiblePoolSlots();
	void _performResizeCommit();
	void remeasureAllEntries();
	PanelRowSlot createPanelRowSlot();
	void bindPanelRow(PanelRowSlot &slot, int filteredIdx);
	void updatePanelPool();

	QString currentChatName() const;
	uint64 currentChatId() const;
	QString currentUserName() const;
	QString currentUserDisplay() const;

	void executePendingAction();

	void saveSettings();
	void loadSettings();

	// Chat persistence
	void saveCurrentChat();
	void loadChat(const QString &chatId);
	void requestChatName(const QString &firstMessage);

	// Panel
	void togglePanel();
	void hidePanel();
	void updatePanelGeometry();
	void rebuildPanelChatList(const QString &filter = QString());
	void rebuildPanelJobsList();
	void resizePanelRows();

	HistoryWidget *_historyWidget = nullptr;

	base::Timer _chatOpenDelayTimer;
	base::Timer _chatOpenRedrawTimer;
	int _chatOpenRedrawsLeft = 0;
	bool _ragSyncTriggered = false;

	void performBackgroundRedraw();

	// Header
	object_ptr<Ui::RpWidget> _headerOverlay = { nullptr };
	object_ptr<Ui::FlatLabel> _chatNameLabel = { nullptr };
	object_ptr<Ui::IconButton> _menuButton = { nullptr };

	object_ptr<Ui::ScrollArea> _scroll = { nullptr };
	Ui::RpWidget *_logInner = nullptr;
	object_ptr<Ui::InputField> _input = { nullptr };
	object_ptr<Ui::IconButton> _sendButton = { nullptr };
	object_ptr<Ui::FlatLabel> _modelLabel = { nullptr };
	object_ptr<Ui::IconButton> _modelArrow = { nullptr };
	object_ptr<Ui::FlatLabel> _contextMeterLabel = { nullptr };
	object_ptr<MimicryErrorBanner> _errorBanner = { nullptr };
	object_ptr<StickyPromptBox> _stickyPromptBox = { nullptr };
	object_ptr<Ui::FlatLabel> _stickyPromptLabel = { nullptr };

	// Chat management panel (overlay)
	Ui::RpWidget *_panelBackdrop = nullptr;
	Ui::RpWidget *_chatPanel = nullptr;
	Ui::IconButton *_panelPlusBtn = nullptr;
	Ui::InputField *_panelSearchField = nullptr;
	Ui::ScrollArea *_panelScroll = nullptr;
	Ui::RpWidget *_panelInner = nullptr;
	Ui::RpWidget *_tasksDivider = nullptr;
	Ui::ScrollArea *_tasksScroll = nullptr;
	Ui::RpWidget *_tasksInner = nullptr;
	Ui::FlatLabel *_panelVersionLabel = nullptr;
	bool _panelVisible = false;
	bool _panelGeometryUpdating = false;
	QPointer<Ui::InputField> _panelRenameEditor;
	base::unique_qptr<Ui::PopupMenu> _panelContextMenu;

	// In-window overlay model menus (NOT OS popup windows — those break
	// alt-tab and stick to virtual desktops): one click-away backdrop over
	// the whole main window plus two sibling panels, both interactive at
	// once; clicking anywhere else closes the whole overlay.
	Ui::RpWidget *_menuBackdrop = nullptr;
	Ui::RpWidget *_modelPanel = nullptr;
	Ui::Menu::Menu *_modelPanelMenu = nullptr;
	Ui::RpWidget *_editPanel = nullptr;
	Ui::Menu::Menu *_editPanelMenu = nullptr;
	std::shared_ptr<QJsonObject> _overlayPrefs;

	// Context usage: the ring button by the input + the breakdown panel.
	Ui::RpWidget *_contextRing = nullptr;
	Ui::RpWidget *_ringTip = nullptr;
	Ui::RpWidget *_usageBackdrop = nullptr;
	Ui::RpWidget *_usagePanel = nullptr;
	QJsonArray _ctxBreakdown;
	qint64 _ctxUsed = 0;
	qint64 _ctxLimit = 0;
	bool _ctxReal = false;
	// Live, server-computed base for the CURRENT model + open Telegram chat
	// (from context.preview): the real System-prompt and Perception token
	// counts. 0 until a preview lands; the meter then falls back to the
	// learned per-model baseline. Refreshed on chat / model / width change.
	qint64 _previewSystem = 0;
	qint64 _previewPerception = 0;
	base::Timer _ctxPreviewTimer;

	void startRenamingChat(const QString &chatId);

	// Chat state
	QString _currentChatId;
	QVector<ChatMeta> _chatIndex;
	QSet<QString> _chatNamePending;

	void resendFromCard(int cardIndex, const QString &newText);

	// Inline editor over a user card.
	//
	// Opens when the user single-clicks a previously-sent message
	// card (see `s.card->clicks()` wiring in `createCardSlot`). The
	// editor is a free-floating panel parented to the Sidebar (NOT
	// the scroll viewport), so it can paint a soft drop shadow and
	// stay perfectly aligned with the card under it as the user
	// scrolls. The card itself is hidden behind the panel for the
	// duration of editing; the panel inflates the underlying
	// `_logEntries[index].cachedHeight` to its own height so cards
	// below get pushed down by the editor's footprint.
	//
	// Closes ONLY on Esc / click-outside (discards), or on submit
	// (which goes through a destructive-commit confirmation modal
	// and then `resendFromCard(index, newText)`). Scrolling out of
	// view does NOT close the editor — it just travels with the
	// card off-screen and reappears when scrolled back in.
	void openInlineEditor(int logEntryIndex);
	void closeInlineEditor();
	void commitInlineEditor();
	void positionInlineEditor();
	[[nodiscard]] int inlineEditorPanelHeight() const;
	void onInlineEditorFieldHeightChanged();
	bool inlineEditorContainsGlobalPos(const QPoint &globalPos) const;

	// Step 4: hover-only "start over from this message" flow.
	//
	// Same destructive-commit confirmation modal as the inline
	// editor. On confirm, calls `resendFromCard(index, originalText)`
	// to regenerate the AI response from this point — the user's
	// message text stays the same, but every subsequent message
	// (theirs and the AI's) is dropped. We model this as "edit and
	// commit with no change" so the same `resendFromCard` code path
	// handles both flows.
	void confirmAndStartOver(int logEntryIndex);
	void confirmAndCommitEdit(int logEntryIndex, const QString &newText);

	// Step 5: 3-dot menu actions on a finished assistant bubble.
	// Both routes go through `_logEntries`-indexed snapshots so
	// the "fork from here" creates a clean child chat truncated AT
	// the AI message (inclusive). The "copy" route uses the
	// soon-to-land smart-copy formatting helpers (Step 7), which
	// stamp `[Thought, Xs]` / `[grepped ...]` prefixes on
	// non-text entries and indent grep details. Until Step 7
	// lands, copy falls back to the plain entry text.
	void showAssistantBubbleMenu(int logEntryIndex, QPoint globalPos);
	void forkChatFromEntry(int logEntryIndex);
	void copyEntryWithSmartFormat(int logEntryIndex);
	[[nodiscard]] QString smartFormatEntryRange(
		int firstEntryIdx,
		int lastEntryIdx) const;

	// Step 6: panel context-menu Fork. Forks at the chat's *current*
	// state (logs as-of the click). When `chatId` is currently
	// streaming — either as the foreground chat or as an unfinished
	// background job — the fork is registered as a stream mirror
	// (Step 9) so the fork keeps receiving the same events as its
	// parent until the parent stream finishes or the user explicitly
	// unlinks the fork (stop / edit / start-over inside the fork).
	// Idle forks are a clean disk-only snapshot.
	void forkChatFromPanel(const QString &chatId);

	// True when the AI is actively streaming text into this exact
	// log entry — i.e. it's the latest assistant message and a
	// stream is in flight. Used to suppress hover affordances on
	// the bubble while the AI is still typing.
	[[nodiscard]] bool isStreamingIntoEntry(int logEntryIndex) const;

	struct UserCardData {
		Ui::RpWidget *anchor = nullptr;
		Ui::RpWidget *card = nullptr;
		Ui::FlatLabel *label = nullptr;
		QString text;
		Fn<void()> onClick;
	};
	std::vector<UserCardData> _userCards;
	int _pressedCardIndex = -1;
	Ui::RpWidget *_bottomSpacer = nullptr;
	Ui::RpWidget *_lastUserBubble = nullptr;

	int lastUserEntryIndex() const;

	QString _selectedModel = u"GPT-4o mini"_q;
	QString _selectedModelId = u"gpt-4o-mini"_q;

	QString _streamRequestId;
	int _logHeight = 0;
	bool _loading = false;
	bool _stopMode = false;
	bool _lastSendWasResend = false;
	// Highest event seq rendered while RESUMING a server-side job. Used only on
	// the resume path to dedupe the buffered-snapshot vs live-events overlap;
	// reset to -1 at each resume start and untouched by the normal stream path.
	int _maxRenderedSeq = -1;
	// This sidebar's Telegram account (captured at construction). Chat storage
	// is bound to it so saves can never leak into another account's folder when
	// the global active account drifts (background sync of another account).
	qint64 _accountId = 0;
	uint64 _mimicryChatId = 0;
	QRect _inputBoxRect;
	QVector<QPair<QString, QString>> _displayLog;
	QVector<QPair<QString, QString>> _contextLog;
	int _lastJobStartIdx = 0;

	void collapseOldJobs();

	// Widget pool virtualization data
	QVector<LogEntry> _logEntries;
	QVector<int> _cumulativeY;
	int _totalLogHeight = 0;
	std::vector<PoolSlot> _aiPool;
	std::vector<CardSlot> _cardPool;
	Ui::RpWidget *_measureBubble = nullptr;
	Ui::FlatLabel *_measureLabelAssistant = nullptr;
	Ui::FlatLabel *_measureLabelSystem = nullptr;
	Ui::FlatLabel *_measureLabelUser = nullptr;
	Ui::FlatLabel *_measureThoughtSummary = nullptr;
	Ui::FlatLabel *_measureThoughtContent = nullptr;
	base::Timer _resizeDebounceTimer;
	bool _resizePending = false;
	bool _bgRedrawScheduled = false;
	crl::time _lastFullRemeasureMs = 0;
	// Index into `_logEntries` of the user card currently being edited
	// inline (the floating editor anchored over the card). -1 when no
	// editor is open. Code paths in `bindCardSlot`, `repositionCardSlot`
	// and `resizeVisiblePoolSlots` consult this to keep the underlying
	// card anchor sized to the editor's footprint instead of the
	// card's natural text height.
	int _editingCardSlotIndex = -1;
	QPointer<Ui::RpWidget> _inlineEditorPanel;
	QPointer<Ui::InputField> _inlineEditorField;
	QPointer<Ui::IconButton> _inlineEditorSend;
	QPointer<Ui::RpWidget> _inlineEditorShadow;
	QString _inlineEditorOriginalText;
	int _inlineEditorCachedHeight = 0;
	rpl::lifetime _inlineEditorLifetime;
	bool _inlineEditorClickOutsideFilterInstalled = false;
	// Set while a destructive-commit confirmation modal is on screen
	// (`confirmAndCommitEdit` / `confirmAndStartOver`). The click-
	// outside filter consults this flag — without it, clicks on the
	// modal itself (or on the dimming overlay) would be treated as
	// "click outside the editor" and yank the editor closed before
	// the user got to confirm. We clear the flag from both the
	// confirm AND the cancel callback so an esc-out / dim-click
	// returns control to the still-open editor.
	bool _inlineEditorModalShowing = false;

	int _nextGroupId = 0;
	int _lastCommittedTextWidth = 0;
	int _lastPoolFirstIdx = -1;
	int _lastPoolLastIdx = -1;

	// Per-turn outer frame (the "response bubble"). One frame per
	// user message — paints a soft rounded border around every AI
	// widget that turn produced (exploration wrappers, stand-alone
	// thoughts, greps, the streaming-thought / streaming-response
	// bubbles, the assistant entry, action cards, etc.). Each frame
	// owns a footer row anchored to its bottom-right that hosts a
	// "Responded in X.Xs" label and a 3-dot menu button. Both the
	// frame border and the footer row are visible only while the
	// cursor is hovering somewhere inside the frame's geometry —
	// see `updateTurnHover` below.
	//
	// Width = `userMessageWidth()`, x = `kPadding`. So each frame
	// edges out flush with the user-card edges; the AI bubbles
	// inside (`availableTextWidth()` ~= 93% of card width) sit
	// horizontally centred, leaving the "padding-in-the-middle-of-
	// the-gap" look the user asked for. Top edge sits in the middle
	// of the wider `kUserToAiSpacing` gap above the AI content;
	// bottom edge sits in the middle of the matching gap below
	// (or above the next user card). Frames are `lower()`-ed so
	// they paint behind their inner content.
	struct AiTurn {
		// Index of the user message in `_logEntries` that opens
		// this turn; everything between this index and the next
		// user-message index belongs to the turn.
		int userLogEntryIdx = -1;
		// Wall-clock timestamps. `startMs` is stamped when the
		// turn first appears in `_aiTurns` (this session); `endMs`
		// is stamped lazily by `relayoutAiTurns` once it sees both
		// `_loading == false` and at least one assistant entry in
		// the turn — so it covers every termination path (success,
		// error, user-stop, queue cancel) without us hunting for
		// every `_loading = false` site.
		qint64 startMs = 0;
		qint64 endMs = 0;
		QPointer<Ui::RpWidget> frame;
		QPointer<Ui::FlatLabel> footerTime;
		QPointer<Ui::IconButton> footerDots;
		// Set by `updateTurnHover`. Drives both the frame's paint
		// (visible-only-on-hover border) and the footer widgets'
		// visibility.
		bool hovered = false;
	};
	std::vector<AiTurn> _aiTurns;
	// Hover-state polling. Mouse-move events only fire on widgets
	// whose mouse-tracking is enabled, so when the cursor stops in
	// a gap between mouse-tracking widgets (e.g., the visual padding
	// below a frame, the seam between the scroll viewport and the
	// input panel) we'd never get a final move to clear the stale
	// hover. The timer fires while at least one turn is hovered,
	// re-runs `updateTurnHover` against `QCursor::pos()`, and stops
	// itself once everything settles.
	base::Timer _turnHoverPollTimer;
	void relayoutAiTurns();
	void clearAiTurns();
	void updateTurnHover(const QPoint &globalPos);
	[[nodiscard]] int lastAssistantInTurn(int userIdx, int nextUserIdx) const;

	// Cross-FlatLabel character-level drag-select. Each selectable
	// FlatLabel inside the log keeps its own native `TextSelection`;
	// this controller wires presses/moves at the sidebar level so a
	// drag that starts in label A and ends in label B paints a
	// proper "anchor → end-of-A | full B-rows | start → cursor in C"
	// highlight using each label's own selection rendering. No
	// overlay widget is involved — the look is a true text
	// highlight, not a colored rectangle around bubbles.
	//
	// `_selPressAnchor` is the {label, char} captured on press;
	// `_selCurrent` is the {label, char} the cursor is currently
	// over (clamped to the nearest label edge when the cursor is in
	// gutter space). `_selVisibleLabels` is the y-ordered snapshot
	// of every visible selectable FlatLabel under `_logInner` taken
	// at activation time — we re-walk on every press so a layout
	// shift mid-session doesn't desync the order.
	struct LabelRef {
		QPointer<Ui::FlatLabel> label;
		int charIdx = 0;
	};
	bool _selArmed = false;
	bool _selActive = false;
	// Application-level event filter is installed only while a
	// cross-label drag is active so a Ctrl+C from anywhere (input
	// field included) routes to our copier. Mirrors the inline
	// editor's click-outside filter; the two flags are independent
	// because each owner can install/uninstall on its own schedule
	// and the actual `installEventFilter` call is shared.
	bool _selAppFilterInstalled = false;
	QPoint _selPressGlobal;
	LabelRef _selPressAnchor;
	LabelRef _selCurrent;
	QVector<QPointer<Ui::FlatLabel>> _selVisibleLabels;
	[[nodiscard]] int displayLogIdxForLogEntry(int logEntryIdx) const;
	[[nodiscard]] QVector<Ui::FlatLabel*> collectVisibleSelectableLabels() const;
	[[nodiscard]] Ui::FlatLabel *labelAt(const QPoint &globalPos) const;
	[[nodiscard]] int labelOrder(Ui::FlatLabel *label) const;
	[[nodiscard]] bool hasCrossLabelSelection() const;
	void updateCrossLabelSelection();
	void clearCrossLabelSelection();
	void copyCrossLabelSelectionToClipboard();

	// Panel chat list virtualization
	std::vector<PanelRowSlot> _panelRowPool;
	QVector<int> _filteredChatIndices;

	QString _lastUserMessageText;

	Ui::RpWidget *_thinkingBubble = nullptr;
	Ui::FlatLabel *_thinkingLabel = nullptr;
	base::Timer _thinkingTimer;
	int _thinkingDots = 0;

	QPointer<Ui::RpWidget> _streamingThoughtBubble;
	QPointer<Ui::FlatLabel> _streamingThoughtLabel;
	// Streaming thought bubble has its own header + chevron so the user
	// sees a live "Thinking for X.Xs" indicator instead of bare text
	// while the model is generating. After finalize the header text
	// flips to "Thought for X.Xs" and the timer stops.
	QPointer<Ui::FlatLabel> _streamingThoughtHeader;
	QPointer<Ui::IconButton> _streamingThoughtChevron;
	bool _streamingThoughtCollapsed = false;
	bool _streamingThoughtFrozen = false;
	base::Timer _streamingThoughtTimer;
	QPointer<Ui::RpWidget> _streamingResponseBubble;
	QPointer<Ui::FlatLabel> _streamingResponseLabel;
	QString _streamingThoughtText;
	QString _streamingResponseText;

	void layoutStreamingThoughtBubble();
	void updateStreamingThoughtHeader();
	void toggleStreamingThoughtCollapsed();
	void freezeStreamingThoughtHeader();

	struct CollapsibleThought {
		QPointer<Ui::RpWidget> row;
		QPointer<Ui::FlatLabel> summary;
		QPointer<Ui::FlatLabel> content;
		QPointer<Ui::IconButton> chevron;
		bool expanded = false;
	};
	QVector<CollapsibleThought> _collapsibleThoughts;
	double _lastThoughtSeconds = 0;
	qint64 _requestStartMs = 0;
	qint64 _thoughtBlockStartMs = 0;
	QPointer<Ui::FlatLabel> _pendingThoughtContent;
	QString _pendingThoughtText;
	bool _expectNewThoughtBlock = false;
	// Deferred close: when the server emits `thought_done` we don't
	// finalize the streaming thought bubble immediately. We just flip
	// this flag and wait for the *next* event to decide. If the next
	// event is another `thought` (consecutive rounds inside the same
	// exploration) we clear the flag and keep appending into the same
	// bubble — that's what makes consecutive rounds merge visually
	// instead of producing a flicker of short bubbles. If the next
	// event is anything else (`grep`, `text`, `exploration_end`, etc.)
	// the dispatcher's drain step finalizes first, then runs the
	// real handler.
	bool _pendingThoughtClose = false;
	bool _scrollToBottomScheduled = false;
	bool _forceScrollToBottom = false;
	bool _lastGenerationAborted = false;
	bool _userWasAtBottom = true;

	Fn<void(const QString &)> _onStreamResponse;
	Fn<void()> _onStreamError;
	QStringList _messageQueue;
	Ui::FlatLabel *_queueCountLabel = nullptr;
	void updateQueueLabel();

	struct ActionMessage {
		QString text;
		int delayMs = 0;
	};
	struct PendingAction {
		QString actionType;
		uint64 targetChatId = 0;
		QString targetChatName;
		QString messageText;
		QVector<ActionMessage> messages;
		QString resolvedDisplayName;
		QString status;
	};

	void resolveActionDisplayName(const QString &targetChatName, uint64 targetChatId, QString &out);
	// Server emits grep `target` as a free-form string. For greps that
	// hit a single chat (history/search/context/date), `target` is a
	// numeric chat_id stringified — the bare BareId magnitude, same
	// shape `resolveActionDisplayName` already takes. For grep_contact
	// it's a literal label ("contacts") and for unknown peers it stays
	// numeric. This wraps the same peer-lookup so the user sees
	// "grepped X in @username" / "grepped X in DisplayName" rather
	// than a raw ID. Inputs that don't parse as positive int64 (or
	// peers we haven't loaded yet) pass through unchanged.
	[[nodiscard]] QString resolveGrepTargetForDisplay(const QString &target) const;
	void createActionEntry(const QString &actionType, uint64 targetChatId, const QString &targetChatName, const QString &messageText, const QVector<ActionMessage> &messages);
	void updateActionLogEntry(const QString &newRole);
	int findActionPendingIndex() const;

	enum class JobPhase : uchar {
		Idle = 0,
		Routing,
		Grepping,
		Drafting,
	};

	struct BackgroundJob {
		QString streamRequestId;
		QString sidebarChatId;
		QString chatDisplayName;

		QVector<QPair<QString, QString>> displayLog;
		QVector<QPair<QString, QString>> contextLog;
		int lastJobStartIdx = 0;

		QString streamingThought;
		QString streamingResponse;
		// FIFO of (query, target) for greps still in flight when the
		// foreground job got detached. Same matching contract as
		// `_activeGreps`: pop_front on `grep_done`.
		QVector<QPair<QString, QString>> activeGreps;
		qint64 thoughtStartMs = 0;
		bool actionShown = false;
		bool finished = false;
		JobPhase phase = JobPhase::Idle;

		// Step 9: panel-fork mirror flag.
		//
		// True for jobs that mirror an in-flight stream owned by a
		// different chat. `streamRequestId` stays empty for mirrors
		// (the mirror does NOT own the underlying RPC stream — it
		// piggy-backs on the parent's via the `_streamMirrors`
		// dispatcher hook) so a stop click in the mirror's chat
		// doesn't accidentally cancel the parent. The foreground
		// reattach path consults this to set `_foregroundIsMirror`
		// and remember the parent chat ID so unlink can find it.
		bool isMirror = false;
		QString mirrorParentChatId;

		std::optional<PendingAction> pendingAction;
	};

	void declinePendingAction();

	void processForegroundEvent(const QJsonObject &obj);
	void processBackgroundEvent(const QString &jobId, const QJsonObject &obj);
	void saveBackgroundJob(const std::shared_ptr<BackgroundJob> &job);
	void detachToBackground();
	void reattachFromBackground(const std::shared_ptr<BackgroundJob> &job);
	void handleBackgroundFinished(const QString &jobId, bool hadError = false);
	void updateBadge();

	QHash<QString, std::shared_ptr<BackgroundJob>> _backgroundJobs;
	QHash<QString, ChatJobStatus> _chatJobStatuses;
	int _badgeCount = 0;
	bool _badgeHasHitl = false;
	bool _badgeHasError = false;
	Ui::RpWidget *_badgeOverlay = nullptr;
	QHash<QString, QString> _chatDrafts;

	// Step 9: panel-fork mid-stream mirroring.
	//
	// Each entry maps a parent stream's *originating chat ID* (the
	// `sidebarChatId` the stream was started from) to the chat IDs of
	// every fork that should be kept in lockstep with it. While the
	// parent stream is in flight, the dispatcher in
	// `startChatRpcStream` re-enters processing for every mirror —
	// foreground if the user is currently viewing the mirror,
	// background otherwise — so the fork sees identical events to the
	// parent without paying for a second RPC stream.
	//
	// Cleared automatically as the parent's stream finishes (after the
	// dispatcher has fanned out the `done` event to every mirror so
	// each fork's BackgroundJob also flips to `finished = true`) and
	// on explicit unlink (stop / edit / start-over inside a fork while
	// it's the foreground chat). Forks created from an *idle* chat
	// don't appear here at all — they're a clean disk-only snapshot.
	QHash<QString, QStringList> _streamMirrors;
	// True when the foreground chat is a mirror of an in-flight parent
	// stream. Set during `reattachFromBackground` for jobs flagged as
	// mirrors; cleared on chat switch / unlink / parent stream done.
	// Stop/edit/start-over consult this to take the unlink path
	// instead of cancelling the parent's stream by accident.
	bool _foregroundIsMirror = false;
	// Parent chat ID of the stream the foreground mirror is bound to.
	// Empty unless `_foregroundIsMirror` is true. Used to look up the
	// right entry in `_streamMirrors` when unlinking.
	QString _mirrorParentChatId;
	void unlinkForegroundMirror();
	[[nodiscard]] QString makeForkChatName(const QString &original) const;
	// Called from the dispatcher lambda after it has routed the event
	// to the parent's normal foreground/background path. Walks the
	// fork list for `parentChatId` and dispatches the same JSON event
	// to each mirror — picking foreground vs background per mirror so
	// the user-visible mirror updates live and quiet ones accumulate
	// in the BackgroundJob like any other off-screen chat.
	void dispatchToStreamMirrors(
		const QString &parentChatId,
		const QJsonObject &params);
	// Build a snapshot BackgroundJob for a fork created mid-stream.
	// `parentJob` is null when forking from the foreground (we read
	// from `_displayLog` / `_streamingThought` etc.); non-null when
	// forking from a chat that's already detached to background.
	void createMirrorJobForFork(
		const QString &forkChatId,
		const QString &forkChatName,
		const QString &parentChatId,
		const std::shared_ptr<BackgroundJob> &parentJob);

	[[nodiscard]] bool actionAutoMode() const;
	bool _actionShownThisTurn = false;
	QString _actionStreamBuffer;

	Ui::RpWidget *_draftingBubble = nullptr;
	Ui::FlatLabel *_draftingLabel = nullptr;
	base::Timer _draftingTimer;
	int _draftingDots = 0;
	void removeDraftingIndicator();

	Ui::RpWidget *_routingBubble = nullptr;
	Ui::FlatLabel *_routingLabel = nullptr;
	base::Timer _routingTimer;
	int _routingDots = 0;
	void removeRoutingIndicator();
	// Parallel grep tracking. Each entry corresponds to one in-flight
	// grep call: the label widget that holds the "grepping ..." text
	// and the (query, target) pair we use to render the dots animation
	// and the final past-tense text. Server emits `grep_done` events
	// in FIFO order with respect to `grep` events (see
	// streaming_tool.py's gather + zip), and the payload doesn't
	// identify which grep finished — so we pop from the front of this
	// list on every `grep_done`. The dots timer iterates ALL entries
	// so multiple parallel greps animate together.
	struct ActiveGrep {
		QPointer<Ui::FlatLabel> label;
		QString query;
		QString target;
	};
	std::vector<ActiveGrep> _activeGreps;
	base::Timer _grepDotsTimer;
	int _grepDots = 0;

	// Exploration container — wraps a single think/review tool call and
	// any grep widgets it issues mid-stream. Active only between the
	// streaming_tool's exploration_start and exploration_end events.
	// While active, new streaming-thought and grep widgets get parented
	// into _explorationInner instead of _logInner so they visually nest
	// inside the wrapper. After exploration_end the wrapper is moved
	// into _finishedExplorations and stays put as a static
	// collapsed/expanded group; the active QPointers reset so the next
	// `exploration_start` builds a brand-new wrapper.
	QPointer<Ui::RpWidget> _explorationBubble;
	QPointer<Ui::RpWidget> _explorationInner;
	QPointer<Ui::FlatLabel> _explorationHeader;
	QPointer<Ui::IconButton> _explorationChevron;
	QString _explorationLabelRunning;
	QString _explorationLabelDone;
	QString _explorationToolKind;
	qint64 _explorationStartMs = 0;
	int _explorationGreps = 0;
	int _explorationInnerHeight = 0;
	bool _explorationExpanded = true;
	bool _explorationActive = false;
	base::Timer _explorationTimer;

	// Persisted per-turn "Responded in X.Xs" durations (seconds), keyed by
	// the turn's user-entry index in `_logEntries`. The AiTurn wall-clock
	// timestamps are session-only, so this survives a reload via a UI-only
	// "responded" marker mirrored into `_displayLog`.
	QHash<int, double> _turnDurationSec;

	// Client-owned run grouping (n+m>1). A "run" is consecutive thought/grep
	// entries; a run with any grep collapses into ONE "Explored" wrapper, a
	// pure-thought run into ONE merged "Thought". The run's FIRST grep is
	// held live here — rendered, but NOT pooled and NOT yet in the persisted
	// log — until a 2nd thought/grep confirms the run (then it is absorbed
	// into the wrapper) or a break ends the run lone (then it is committed as
	// a plain standalone grep). That is what keeps a single grep a plain line
	// rather than a one-item wrapper. The wrapper itself is the existing
	// _exploration* machinery, opened by the client instead of by the
	// server's per-call exploration_start/end markers (now inert).
	QPointer<Ui::RpWidget> _pendingGrepBubble;
	QString _pendingGrepText;  // final "grepped…" text, committed on resolve

	// Finalised exploration wrappers. Every entry is a wrapper that
	// has already received `exploration_end`; its `bubble` widget is
	// still alive in `_logInner` and its `expanded` flag drives the
	// click-to-toggle behaviour. We keep them around because users
	// often want to re-expand a closed "Explored for X.Xs" block to
	// look at what was thought / grepped — without this list we'd
	// have nowhere to route the click.
	struct FinishedExploration {
		QPointer<Ui::RpWidget> bubble;
		QPointer<Ui::RpWidget> inner;
		QPointer<Ui::FlatLabel> header;
		QPointer<Ui::IconButton> chevron;
		int innerHeight = 0;
		bool expanded = false;
		// Stored separately because Ui::FlatLabel has no text getter
		// — replayBuildWrapperEnd needs the past-tense label so it can
		// stamp "<labelDone> for X.Xs" once it sees the matching end
		// marker, and toggle helpers may want to re-use it later.
		QString labelDone;
		// `_displayLog` indices spanned by this wrapper. Set at
		// `endExploration` (live) / `replayBuildWrapperEnd` (replay)
		// when the closing marker is appended; used by the sidebar
		// selection controller to map a hover/click on the wrapper
		// to a contiguous range of log entries (for smart-formatted
		// copy).
		int displayLogStartIdx = -1;
		int displayLogEndIdx = -1;
	};
	std::vector<FinishedExploration> _finishedExplorations;

	// Finalised inner thought bubbles. When a streaming thought ends
	// inside an exploration wrapper (because <end_of_thought> arrived
	// or a grep started after it), we force-collapse the bubble and
	// register it here so the click filter can still toggle it open
	// even after the streaming pointers are nulled. `wrapperBubble`
	// links the entry back to its owning wrapper (live or finished)
	// so the toggle helper can shift siblings inside the right inner
	// column and propagate the height delta to the right `_logInner`
	// child.
	struct FinishedInnerThought {
		QPointer<Ui::RpWidget> bubble;
		QPointer<Ui::FlatLabel> header;
		QPointer<Ui::FlatLabel> content;
		QPointer<Ui::IconButton> chevron;
		QPointer<Ui::RpWidget> wrapperBubble;
		bool expanded = false;
		// `_displayLog` index of the matching `thought` entry. Set at
		// finalize / replay time so the sidebar selection controller
		// can resolve a hover on the inner bubble to the right slice
		// of the persisted log.
		int displayLogIdx = -1;
	};
	std::vector<FinishedInnerThought> _finishedInnerThoughts;

	// While `loadChat` is replaying a persisted display log, this
	// holds the index into `_finishedExplorations` of the wrapper
	// currently being filled with inner items (or -1 when we're not
	// inside one). Live streaming flow does not use this — the live
	// path goes through `startExploration` / `endExploration` and
	// the `_explorationActive` machinery directly.
	int _replayActiveWrapperIdx = -1;

	void startExploration(
		const QString &labelRunning,
		const QString &labelDone,
		const QString &toolKind,
		int slotY = -1);
	void endExploration(int durationMsFromServer);
	void commitPendingGrep();
	void closeActiveExplorationOnError(bool commitPending = true);
	void toggleExplorationExpanded();
	void layoutExplorationContents();
	void updateExplorationRunningHeader();
	void layoutFinishedExploration(FinishedExploration &fx, bool recount = true);
	void toggleFinishedExploration(FinishedExploration &fx);
	void layoutFinishedInnerThought(FinishedInnerThought &ft);
	void toggleFinishedInnerThought(FinishedInnerThought &ft);
	// Per user spec: when the wrapper goes collapsed -> expanded,
	// every finished inner thought belonging to it resets to
	// collapsed. The streaming thought (if any) keeps whatever
	// state it already had. After the reset we re-stack the inner
	// column from the top so the wrapper's bubble height matches
	// the new compact layout. Called from both
	// `toggleExplorationExpanded` (live) and
	// `toggleFinishedExploration` (closed) on the expand transition.
	void resetFinishedInnerThoughtsForWrapper(
		Ui::RpWidget *wrapperBubble,
		Ui::RpWidget *wrapperInner,
		int *wrapperInnerHeightPtr);
	void replayBuildWrapperStart(const QString &text);
	void replayBuildWrapperEnd(const QString &text);
	void replayBuildInnerEntry(const QString &role, const QString &text);
	[[nodiscard]] QWidget *currentBubbleParent();
	[[nodiscard]] int contentXForBubble(QWidget *parent) const;
	[[nodiscard]] int nextYForBubble() const;
	void bumpYForBubble(int newBottom);

	// Width budget for a bubble that lives directly under `parent`.
	// Inner-exploration bubbles must subtract the wrapper's left
	// indent so their natural width doesn't overflow the wrapper's
	// right edge. Top-level bubbles get the full availableTextWidth.
	[[nodiscard]] int textWidthForParent(QWidget *parent) const;
	[[nodiscard]] int explorationInnerLeftPad() const;

	// Returns the bottom of the visually-rendered log (pool entries
	// AND any non-pool live widgets like an exploration wrapper that
	// outlives its tool call). The transient indicator removers
	// (`removeRoutingIndicator` / `removeDraftingIndicator` /
	// `removeThinkingBubble`) used to do `_logHeight = _totalLogHeight`
	// which silently dropped any persistent non-pool widgets back
	// behind the next placement, so the next bubble would draw on
	// top of an exploration wrapper. This helper walks the children
	// once and returns a value safe to assign to `_logHeight`.
	[[nodiscard]] int currentVisibleLogBottom() const;

	// Hand off the streaming response widget to the pool at its
	// current Y so the swap from "live widget" to "pool slot" is
	// visually invisible. Going through `appendToLog` here would
	// place the new pool entry at `_logHeight + spacing` (the clamp
	// in appendToLog skips past live widgets) which sits a full
	// response-height below where the streaming bubble was — that
	// would manifest as a sudden jump on every job completion.
	// Returns true iff a flush actually happened.
	bool flushStreamingResponseToPool();

};

} // namespace Mimicry
