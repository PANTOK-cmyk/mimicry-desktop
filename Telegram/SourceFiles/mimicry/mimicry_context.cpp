/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#include "mimicry/mimicry_context.h"
#include "mimicry/mimicry_fernet.h"
#include "mimicry/mimicry_sync.h"

#include "api/api_common.h"
#include "apiwrap.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_peer.h"
#include "data/data_types.h"
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QRegularExpression>
#include "mimicry/mimicry_config.h"
#include "mimicry/mimicry_rpc.h"
#include "mimicry/mimicry_server_process.h"
#include "mimicry/mimicry_excluded_chats.h"
#include "data/data_folder.h"
#include "data/data_chat_filters.h"
#include "dialogs/dialogs_main_list.h"
#include "dialogs/dialogs_row.h"
#include "logs.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/view/history_view_element.h"
#include "data/data_peer_id.h"
#include "data/data_types.h"
#include "base/unixtime.h"
#include "base/weak_ptr.h"
#include "mtproto/mtproto_response.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/checkbox.h"
#include "ui/wrap/vertical_layout.h"
#include "ui/vertical_list.h"
#include "ui/text/text_utilities.h"
#include "window/window_session_controller.h"
#include "styles/style_layers.h"
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QRandomGenerator>
#include <QtCore/QTimer>
#include <QtCore/QUuid>
#include <QtCore/QUrlQuery>
#include <crl/crl_async.h>
#include <crl/crl_on_main.h>
#include <rpl/event_stream.h>
#include <rpl/lifetime.h>
#include <rpl/producer.h>
#include <rpl/variable.h>

#include <atomic>
#include <optional>

namespace Mimicry {

bool RagSyncInProgress = false;
base::weak_ptr<Main::Session> RagPendingCheckSyncWeak;
bool RagPendingSyncCoalesce = false;
std::atomic<int> ActiveGrepCrawlJobs{ 0 };
QString CrawlerSessionId;

namespace {

// One consistent agent-facing identity for any peer: the @username when it
// has one, else the display name as a fallback (basic groups and contacts
// who never set a username, e.g. "Virtual Pilat"). Everything the agent
// refers to a chat/contact AS — the meta `chat_name`, grep targets, chat
// titles — routes through here, so the label is never the ambiguous mix of
// usernames and free-form display names that made "@pant1k3" and "Аня" sit
// side by side as if they were the same kind of thing.
[[nodiscard]] QString AgentFacingName(PeerData *peer) {
	if (!peer) {
		return {};
	}
	const auto uname = peer->username();
	return uname.isEmpty() ? peer->name() : (u"@"_q + uname);
}

} // namespace

namespace detail {

[[nodiscard]] History *HistoryFromDialogRow(Dialogs::Row *row) {
	if (!row) {
		return nullptr;
	}
	const auto &key = row->key();
	if (const auto h = key.history()) {
		return h;
	}
	return key.owningHistory();
}

void ForEachDialogHistory(
		not_null<Main::Session*> session,
		Fn<void(not_null<History*>)> callback) {
	const auto invokeList = [&](const Dialogs::IndexedList *list) {
		if (!list) {
			return;
		}
		for (const auto row : list->all()) {
			const auto h = HistoryFromDialogRow(row.get());
			if (!h || !h->peer.get()) {
				continue;
			}
			callback(h);
		}
	};
	invokeList(session->data().chatsList()->indexed());
	for (const auto &filter : session->data().chatsFilters().list()) {
		const auto fid = filter.id();
		if (!fid) {
			continue;
		}
		invokeList(session->data().chatsFilters().chatsList(fid)->indexed());
	}
	session->data().enumerateLoadedFolders([&](not_null<Data::Folder*> folder) {
		invokeList(folder->chatsList()->indexed());
	});
}

enum class SyncTelemetryPhase : uchar {
	Idle = 0,
	PingWait,
	CheckBody,
	Crawling,
};

void LogSyncPhase(SyncTelemetryPhase phase) {
	switch (phase) {
	case SyncTelemetryPhase::Idle: LOG(("Mimicry RAG phase: Idle")); break;
	case SyncTelemetryPhase::PingWait: LOG(("Mimicry RAG phase: PingWait")); break;
	case SyncTelemetryPhase::CheckBody: LOG(("Mimicry RAG phase: CheckBody")); break;
	case SyncTelemetryPhase::Crawling: LOG(("Mimicry RAG phase: Crawling")); break;
	}
}

void QueuePendingCheckAndSync(not_null<Main::Session*> session) {
	if (RagPendingCheckSyncWeak.get()) {
		RagPendingSyncCoalesce = true;
	}
	RagPendingCheckSyncWeak = base::make_weak(session.get());
}

void DrainPendingCheckAndSync() {
	const auto weak = RagPendingCheckSyncWeak;
	RagPendingCheckSyncWeak = {};
	const auto coalesce = RagPendingSyncCoalesce;
	RagPendingSyncCoalesce = false;
	if (const auto s = weak.get()) {
		crl::on_main(s, [weak, coalesce] {
			if (const auto session = weak.get()) {
				Context::CheckAndSync(not_null(session));
				if (coalesce && weak.get()) {
					QTimer::singleShot(0, [weak] {
						if (const auto s2 = weak.get()) {
							Context::CheckAndSync(not_null(s2));
						}
					});
				}
			}
		});
	}
}

// Profile/group hints (rag_aux.bin flags) — cross-checked against on-disk shards.
struct DatEntry { int P = 0; int G = 0; };

[[nodiscard]] QSet<qint64> ScanShardIds(qint64 acc = 0) {
	QSet<qint64> ids;
	const auto dir = QDir((acc > 0) ? Context::RagDirForAccount(acc) : Context::RagDir());
	for (const auto &entry : dir.entryList({u"chat_*.enc"_q}, QDir::Files)) {
		auto name = entry;
		name.remove(0, 5);
		name.chop(4);
		bool ok = false;
		const auto id = name.toLongLong(&ok);
		if (ok && id > 0) ids.insert(id);
	}
	return ids;
}

[[nodiscard]] QMap<qint64, DatEntry> LoadProfileGroupingState(qint64 acc = 0) {
	QMap<qint64, Mimicry::Sync::ChatAux> aux;
	Mimicry::Sync::LoadAux(aux, acc);
	const auto shards = ScanShardIds(acc);
	QMap<qint64, DatEntry> out;
	for (auto it = aux.begin(); it != aux.end(); ++it) {
		const auto id = it.key();
		if (id <= 0) {
			continue;
		}
		DatEntry e;
		e.P = (it.value().flags & Mimicry::Sync::kAuxFlagProfiled) ? 1 : 0;
		e.G = (it.value().flags & Mimicry::Sync::kAuxFlagGrouped) ? 1 : 0;
		if (e.P == 1 && !shards.contains(id)) {
			e.P = 0;
			e.G = 0;
		}
		out[id] = e;
	}
	for (const auto id : shards) {
		if (!out.contains(id)) {
			out[id] = { 0, 0 };
		}
	}
	return out;
}

void SaveProfileGroupingState(const QMap<qint64, DatEntry> &dat, qint64 acc = 0) {
	QMap<qint64, Mimicry::Sync::ChatAux> aux;
	Mimicry::Sync::LoadAux(aux, acc);
	bool touched = false;
	for (auto it = dat.begin(); it != dat.end(); ++it) {
		const auto id = it.key();
		if (id <= 0) {
			continue;
		}
		auto &a = aux[id];
		a.chatId = id;
		if (it.value().P) {
			a.flags |= Mimicry::Sync::kAuxFlagProfiled;
		} else {
			a.flags &= ~Mimicry::Sync::kAuxFlagProfiled;
		}
		if (it.value().G) {
			a.flags |= Mimicry::Sync::kAuxFlagGrouped;
		} else {
			a.flags &= ~Mimicry::Sync::kAuxFlagGrouped;
		}
		touched = true;
	}
	if (touched) {
		Mimicry::Sync::SaveAux(aux, acc);
	}
}
constexpr int kActivitySearchLimit = 2000;
constexpr int kKeyMembersLimit = 10;
constexpr const char *kOlderThanCache = "Older than cache";

struct ActivityTimestamps {
	QString lastInteraction;
	QString iWrote;
	QString theyWrote;
};

[[nodiscard]] ActivityTimestamps ExtractActivityFromHistory(
		not_null<History*> history) {
	ActivityTimestamps result = {
		u"Never"_q,
		kOlderThanCache,
		kOlderThanCache,
	};
	if (history->blocks.empty()) {
		return result;
	}
	const auto formatDate = [](TimeId date) {
		return date > 0
			? base::unixtime::parse(date).toString(u"yyyy-MM-dd HH:mm"_q)
			: u"Never"_q;
	};
	HistoryItem *lastActivity = nullptr;
	HistoryItem *lastMine = nullptr;
	HistoryItem *lastTheirs = nullptr;
	int checked = 0;
	for (auto blockIt = history->blocks.rbegin();
			blockIt != history->blocks.rend() && checked < kActivitySearchLimit;
			++blockIt) {
		const auto block = blockIt->get();
		for (auto msgIt = block->messages.rbegin();
				msgIt != block->messages.rend() && checked < kActivitySearchLimit;
				++msgIt) {
			const auto element = msgIt->get();
			const auto item = element->data();
			if (!lastActivity) {
				lastActivity = item.get();
			}
			if (item->isRegular() && !item->isService()) {
				if (item->out()) {
					if (!lastMine) {
						lastMine = item.get();
					}
				} else {
					if (!lastTheirs) {
						lastTheirs = item.get();
					}
				}
			}
			++checked;
		}
	}
	result.lastInteraction = lastActivity
		? formatDate(lastActivity->date())
		: u"Never"_q;
	result.iWrote = lastMine ? formatDate(lastMine->date()) : kOlderThanCache;
	result.theyWrote = lastTheirs
		? formatDate(lastTheirs->date())
		: kOlderThanCache;
	return result;
}

[[nodiscard]] QString GetKeyMembers(PeerData *peer) {
	QStringList parts;
	auto add = [&](const QString &name, const QString &role) {
		if (parts.size() < kKeyMembersLimit) {
			parts.push_back(u"%1 (%2)"_q.arg(name, role));
		}
	};
	if (const auto chat = peer->asChat()) {
		struct Entry { not_null<UserData*> user; int priority; };
		std::vector<Entry> sorted;
		for (const auto user : chat->participants) {
			int p = 0;
			if (chat->admins.contains(user)) {
				p = (user->id == chat->creator) ? 3 : 2;
			} else if (user->isContact()) {
				p = 1;
			}
			sorted.push_back({ user, p });
		}
		ranges::sort(sorted, [](const Entry &a, const Entry &b) {
			return a.priority > b.priority;
		});
		for (const auto &e : sorted) {
			const auto role = (e.user->id == chat->creator)
				? u"Creator"_q
				: (chat->admins.contains(e.user)
					? u"Admin"_q
					: (e.user->isContact() ? u"Contact"_q : u"Member"_q));
			add(e.user->name(), role);
		}
	} else if (const auto channel = peer->asChannel()) {
		if (channel->mgInfo) {
			struct Entry { not_null<UserData*> user; int priority; };
			std::vector<Entry> sorted;
			for (const auto user : channel->mgInfo->lastParticipants) {
				int p = 0;
				if (user == channel->mgInfo->creator) {
					p = 3;
				} else if (channel->mgInfo->lastAdmins.contains(user)) {
					p = 2;
				} else if (user->isContact()) {
					p = 1;
				}
				sorted.push_back({ user, p });
			}
			ranges::sort(sorted, [](const Entry &a, const Entry &b) {
				return a.priority > b.priority;
			});
			for (const auto &e : sorted) {
				const auto role = (e.user == channel->mgInfo->creator)
					? u"Creator"_q
					: (channel->mgInfo->lastAdmins.contains(e.user)
						? u"Admin"_q
						: (e.user->isContact() ? u"Contact"_q : u"Member"_q));
				add(e.user->name(), role);
			}
		}
	}
	return parts.isEmpty() ? u"<none loaded>"_q : parts.join(u", "_q);
}

[[nodiscard]] int GetMemberCount(PeerData *peer) {
	if (const auto user = peer->asUser()) {
		return 2;
	}
	if (const auto chat = peer->asChat()) {
		return std::max(chat->count, 0);
	}
	if (const auto channel = peer->asChannel()) {
		return channel->membersCountKnown() ? channel->membersCount() : -1;
	}
	return -1;
}

struct PeerContext {
	PeerId id;
	QString title;
	QString type;
	QString role;
	QString bio;
	int memberCount = -1;
};

[[nodiscard]] std::optional<PeerContext> CollectPeerInfo(PeerData *peer) {
	if (!peer) {
		return std::nullopt;
	}
	if (peer->isBlocked()) {
		return std::nullopt;
	}
	if (const auto user = peer->asUser()) {
		if (user->isInaccessible()) {
			return std::nullopt;
		}
		PeerContext ctx;
		ctx.id = peer->id;
		ctx.title = AgentFacingName(peer);
		ctx.type = u"Private"_q;
		if (user->isSelf()) {
			ctx.role = u"Self"_q;
		} else if (user->isBot()) {
			ctx.role = u"Bot"_q;
		} else if (user->isContact()) {
			ctx.role = u"Contact"_q;
		} else {
			ctx.role = u"User"_q;
		}
		ctx.bio = peer->about();
		ctx.memberCount = GetMemberCount(peer);
		return ctx;
	}
	if (const auto chat = peer->asChat()) {
		if (chat->isDeactivated() || chat->isForbidden()) {
			return std::nullopt;
		}
		if (!chat->amIn()) {
			return std::nullopt;
		}
		PeerContext ctx;
		ctx.id = peer->id;
		ctx.title = AgentFacingName(peer);
		ctx.type = u"Group"_q;
		ctx.role = chat->amCreator() ? u"Creator"_q
			: chat->hasAdminRights() ? u"Admin"_q
			: u"Member"_q;
		ctx.bio = peer->about();
		ctx.memberCount = GetMemberCount(peer);
		return ctx;
	}
	if (const auto channel = peer->asChannel()) {
		if (channel->isForbidden()) {
			return std::nullopt;
		}
		if (!channel->amIn()) {
			return std::nullopt;
		}
		PeerContext ctx;
		ctx.id = peer->id;
		ctx.title = AgentFacingName(peer);
		ctx.type = channel->isMegagroup() ? u"Group"_q : u"Channel"_q;
		ctx.role = channel->amCreator() ? u"Creator"_q
			: channel->hasAdminRights() ? u"Admin"_q
			: u"Member"_q;
		ctx.bio = peer->about();
		ctx.memberCount = GetMemberCount(peer);
		return ctx;
	}
	return std::nullopt;
}

/** Same strings as crawler JSON: private, group, channel, bot (not "Private" for bots). */
[[nodiscard]] QString MimicryChatTypeForApi(PeerData *peer) {
	const auto ctx = CollectPeerInfo(peer);
	if (!ctx) {
		return {};
	}
	if (ctx->role == u"Bot"_q) {
		return u"bot"_q;
	}
	return ctx->type.toLower();
}

/** Private + group chats get LLM relationship groups; not channels/bots. */
[[nodiscard]] bool PeerEligibleForSocialGroupAssignment(PeerData *peer) {
	const auto t = MimicryChatTypeForApi(peer);
	return t == u"private"_q || t == u"group"_q;
}

[[nodiscard]] QJsonArray CollectChatMetaList(not_null<Main::Session*> session) {
	// Full dialog list. No client-side filtering by spammy/completeness — the
	// server decides what to skip based on its own verification against the
	// uploaded meta shard (existing_shard_ids path). Step 1 (completeness)
	// needs to see every eligible chat, including noisy groups; step 2
	// (incremental) handles noisy exclusion server-side via the spammy flag.
	QJsonArray arr;
	QSet<qint64> seen;
	ForEachDialogHistory(session, [&](not_null<History*> history) {
		const auto peer = history->peer.get();
		const auto ctx = CollectPeerInfo(peer);
		if (!ctx) {
			return;
		}
		const auto id = static_cast<qint64>(ctx->id.value);
		if (Mimicry::Excluded::IsExcluded(id)) {
			return;
		}
		if (seen.contains(id)) {
			return;
		}
		seen.insert(id);
		QJsonObject obj;
		obj[u"chat_id"_q] = static_cast<double>(ctx->id.value);
		obj[u"chat_name"_q] = ctx->title;
		obj[u"type"_q] = MimicryChatTypeForApi(peer);
		obj[u"role"_q] = ctx->role;
		obj[u"total_members"_q] = ctx->memberCount >= 0 ? ctx->memberCount : 0;
		arr.append(obj);
	});
	return arr;
}

void IterateChatList(
		not_null<Main::Session*> session,
		const Dialogs::IndexedList *list,
		int &index,
		int &managedChannels,
		int &contacts,
		int &readOnlyChannels,
		int &groups,
		int &bots,
		int &other) {
	const auto &all = list->all();
	LOG(("Mimicry RAG: [MIMICRY_INDEX] Iterating list with %1 rows").arg(all.size()));
	for (const auto &row : all) {
		const auto history = HistoryFromDialogRow(row.get());
		const auto peer = history ? history->peer.get() : nullptr;
		const auto ctx = CollectPeerInfo(peer);
		if (!ctx) {
			continue;
		}
		++index;
		const auto roleStr = ctx->role.isEmpty() ? u"Unknown"_q : ctx->role;
		const auto activity = history
			? ExtractActivityFromHistory(history)
			: ActivityTimestamps{ u"Never"_q, kOlderThanCache, kOlderThanCache };
		const auto memberStr = ctx->memberCount >= 0
			? QString::number(ctx->memberCount)
			: u"Unknown"_q;
		const auto keyMembers = (ctx->type == u"Group"_q || ctx->type == u"Channel"_q)
			? GetKeyMembers(peer)
			: QString();

		LOG(("[MIMICRY_INDEX] [%1] \"%2\" (ID: %3)")
			.arg(ctx->type.toUpper())
			.arg(ctx->title)
			.arg(ctx->id.value));
		LOG(("[MIMICRY_INDEX]    Role: %1").arg(roleStr));
		LOG(("[MIMICRY_INDEX]    Bio: %1").arg(ctx->bio.isEmpty() ? u"<none>"_q : ctx->bio));
		LOG(("[MIMICRY_INDEX]    Total Members: %1").arg(memberStr));
		if (!keyMembers.isEmpty()) {
			LOG(("[MIMICRY_INDEX]    Members: %1").arg(keyMembers));
		}
		LOG(("[MIMICRY_INDEX]    Activity:"));
		LOG(("[MIMICRY_INDEX]       - Last Interaction: %1").arg(activity.lastInteraction));
		LOG(("[MIMICRY_INDEX]       - I wrote: %1").arg(activity.iWrote));
		LOG(("[MIMICRY_INDEX]       - They wrote: %1").arg(activity.theyWrote));
		LOG(("[MIMICRY_INDEX]    [LLM] Topics: <Pending Analysis>"));
		LOG(("[MIMICRY_INDEX]    [LLM] Nicknames: <Pending Analysis>"));
		if (ctx->type == u"Channel"_q && ctx->role == u"Creator"_q) {
			++managedChannels;
		} else if (ctx->type == u"Channel"_q && ctx->role == u"Member"_q) {
			++readOnlyChannels;
		} else if (ctx->type == u"Private"_q && ctx->role == u"Contact"_q) {
			++contacts;
		} else if (ctx->type == u"Group"_q) {
			++groups;
		} else if (ctx->type == u"Private"_q && ctx->role == u"Bot"_q) {
			++bots;
		} else {
			++other;
		}
	}
}

const QRegularExpression kCardRegex(
	u"\\b\\d{4}[ -]?\\d{4}[ -]?\\d{4}[ -]?\\d{4}\\b"_q);
const QRegularExpression kBtcRegex(
	u"\\b(1|3)[a-km-zA-HJ-NP-Z1-9]{25,34}\\b"_q);
const QRegularExpression kBtcBech32Regex(
	u"\\bbc1[qpzry9x8gf2tvdw0s3jn54khce6mua7l]{25,90}\\b"_q);
const QRegularExpression kEthRegex(
	u"\\b0x[a-fA-F0-9]{40}\\b"_q);
const QRegularExpression kIbanRegex(
	u"\\b[A-Z]{2}\\d{2}[A-Z0-9]{11,30}\\b"_q);
const QRegularExpression kPhoneRegex(
	u"\\b\\+?\\d[\\d\\s\\-]{8,14}\\d\\b"_q);
const QRegularExpression kPassportRegex(
	u"\\b\\d{2}\\s?\\d{2}\\s?\\d{6}\\b"_q);
const QRegularExpression kSnilsRegex(
	u"\\b\\d{3}-\\d{3}-\\d{3}\\s?\\d{2}\\b"_q);

[[nodiscard]] QString FilterSensitiveText(QString text) {
	if (Context::FilterSensitiveData) {
		text.replace(kCardRegex, u"[CARD_HIDDEN]"_q);
		text.replace(kBtcRegex, u"[CRYPTO_HIDDEN]"_q);
		text.replace(kBtcBech32Regex, u"[CRYPTO_HIDDEN]"_q);
		text.replace(kEthRegex, u"[CRYPTO_HIDDEN]"_q);
		text.replace(kIbanRegex, u"[IBAN_HIDDEN]"_q);
		text.replace(kPhoneRegex, u"[PHONE_HIDDEN]"_q);
		text.replace(kPassportRegex, u"[PASSPORT_HIDDEN]"_q);
		text.replace(kSnilsRegex, u"[SNILS_HIDDEN]"_q);
	}
	return text;
}

// --- Ping-Pong Crawler ---
const QRegularExpression kFloodWaitRegex(u"^FLOOD_WAIT_(\\d+)$"_q);

void OnCrawlerSubmitReply(
		not_null<Main::Session*> session,
		const QJsonObject &obj,
		const QString &grepJobId);

void SubmitEmptyAndContinue(
		not_null<Main::Session*> session,
		qint64 chatId,
		const QString &chatName,
		const QString &grepJobId) {
	QJsonObject root;
	root[u"chat_id"_q] = static_cast<double>(chatId);
	root[u"chat_name"_q] = chatName.isEmpty() ? u"<unknown>"_q : chatName;
	root[u"messages"_q] = QJsonArray();
	root[u"next_offset_id"_q] = 0;
	if (!grepJobId.isEmpty()) {
		root[u"grep_job_id"_q] = grepJobId;
	}
	if (!CrawlerSessionId.isEmpty()) {
		root[u"session_id"_q] = CrawlerSessionId;
	}
	const auto weak = base::make_weak(session.get());
	const auto jid = grepJobId;
	root[u"account_id"_q] = static_cast<double>(qint64(session->uniqueId()));
	Mimicry::Rpc::Call(u"crawler.submit"_q, root, [=](QJsonValue result, QString error) {
		if (!error.isEmpty() || !result.isObject()) {
			LOG(("Mimicry RAG: crawler.submit failed: %1").arg(error.isEmpty() ? u"bad_response"_q : error));
			if (!jid.isEmpty()) {
				ActiveGrepCrawlJobs.fetch_sub(1);
			} else {
				RagSyncInProgress = false;
				DrainPendingCheckAndSync();
			}
			return;
		}
		if (const auto s = weak.get()) {
			OnCrawlerSubmitReply(not_null(s), result.toObject(), jid);
		} else {
			if (!jid.isEmpty()) {
				ActiveGrepCrawlJobs.fetch_sub(1);
			} else {
				RagSyncInProgress = false;
				DrainPendingCheckAndSync();
			}
		}
	});
}

void DoCrawlerFetch(
		not_null<Main::Session*> session,
		qint64 chatId,
		const QString &chatName,
		qint64 offsetId,
		int limit,
		const QString &grepJobId) {
	// chat_id is the full PeerId.value (64-bit); toInt() truncates channels/supergroups
	const auto peerId = PeerId(PeerIdHelper(static_cast<BareId>(chatId)));
	const auto peer = session->data().peer(peerId);
	if (!peer->isLoaded()) {
		LOG(("Mimicry RAG: Peer not loaded for chat_id %1, requesting...").arg(chatId));
		// Peer exists but not loaded - try MTP anyway; it may fetch and load
	}

	session->api().request(MTPmessages_GetHistory(
		peer->input(),
		MTP_int(static_cast<int>(offsetId)),
		MTP_int(0),
		MTP_int(0),
		MTP_int(limit),
		MTP_int(0),
		MTP_int(0),
		MTP_long(0)
	)).done([=](const MTPmessages_Messages &result) {
		const QVector<MTPMessage> *messageList = nullptr;
		result.match([&](const MTPDmessages_messagesNotModified &) {
		}, [&](const MTPDmessages_messages &d) {
			peer->owner().processUsers(d.vusers());
			peer->owner().processChats(d.vchats());
			messageList = &d.vmessages().v;
		}, [&](const MTPDmessages_messagesSlice &d) {
			peer->owner().processUsers(d.vusers());
			peer->owner().processChats(d.vchats());
			messageList = &d.vmessages().v;
		}, [&](const MTPDmessages_channelMessages &d) {
			peer->owner().processUsers(d.vusers());
			peer->owner().processChats(d.vchats());
			messageList = &d.vmessages().v;
		});

		if (!messageList || messageList->isEmpty()) {
			QJsonObject root;
			root[u"chat_id"_q] = static_cast<double>(chatId);
			root[u"chat_name"_q] = AgentFacingName(peer);
			root[u"messages"_q] = QJsonArray();
			root[u"next_offset_id"_q] = 0;
			if (!grepJobId.isEmpty()) {
				root[u"grep_job_id"_q] = grepJobId;
			}
			if (!CrawlerSessionId.isEmpty()) {
				root[u"session_id"_q] = CrawlerSessionId;
			}
			const auto weak = base::make_weak(session.get());
			const auto jid = grepJobId;
			root[u"account_id"_q] = static_cast<double>(qint64(session->uniqueId()));
			Mimicry::Rpc::Call(u"crawler.submit"_q, root, [=](QJsonValue result, QString error) {
				if (!error.isEmpty() || !result.isObject()) {
					LOG(("Mimicry RAG: crawler.submit failed: %1").arg(error.isEmpty() ? u"bad_response"_q : error));
					if (!jid.isEmpty()) {
						ActiveGrepCrawlJobs.fetch_sub(1);
					} else {
						RagSyncInProgress = false;
						DrainPendingCheckAndSync();
					}
					return;
				}
				if (const auto s = weak.get()) {
					OnCrawlerSubmitReply(not_null(s), result.toObject(), jid);
				} else {
					if (!jid.isEmpty()) {
						ActiveGrepCrawlJobs.fetch_sub(1);
					} else {
						RagSyncInProgress = false;
						DrainPendingCheckAndSync();
					}
				}
			});
			return;
		}

		QJsonArray jsonMessages;
		for (const auto &message : *messageList) {
			message.match([&](const MTPDmessage &d) {
				QString text = qs(d.vmessage());
				QString mediaPlaceholder;
				if (const auto media = d.vmedia()) {
					mediaPlaceholder = media->match(
						[](const MTPDmessageMediaPhoto &) { return u"[image]"_q; },
						[&](const MTPDmessageMediaDocument &doc) {
							if (doc.is_voice()) return u"[audio]"_q;
							if (doc.is_video() || doc.is_round()) return u"[video]"_q;
							const auto docData = doc.vdocument();
							if (docData && docData->type() == mtpc_document) {
								for (const auto &attr : docData->c_document().vattributes().v) {
									if (attr.type() == mtpc_documentAttributeAnimated) {
										return u"[gif]"_q;
									}
								}
							}
							return u"[file]"_q;
						},
						[](const auto &) { return QString(); });
				}
				if (text.isEmpty() && mediaPlaceholder.isEmpty()) return;
				if (!mediaPlaceholder.isEmpty()) {
					text = text.isEmpty() ? mediaPlaceholder : (text + u" "_q + mediaPlaceholder);
				}
				text = FilterSensitiveText(std::move(text));

				const auto isOut = (d.vflags().v & MTPDmessage::Flag::f_out) != 0;
				QString sender = isOut ? u"You"_q : QString();
				if (!isOut && d.vfrom_id()) {
					const auto fromPeerId = peerFromMTP(*d.vfrom_id());
					if (const auto fromPeer = peer->owner().peerLoaded(fromPeerId)) {
						sender = fromPeer->name();
					} else {
						sender = u"Peer"_q;
					}
				}
				if (sender.isEmpty()) sender = peer->name();

				QJsonObject msgObj;
				msgObj[u"timestamp"_q] = static_cast<double>(d.vdate().v);
				msgObj[u"sender"_q] = sender;
				msgObj[u"text"_q] = text;
				jsonMessages.append(msgObj);
			}, [](const MTPDmessageService &) {}, [](const MTPDmessageEmpty &) {});
		}

		const int lastId = IdFromMessage(messageList->back()).bare;
		QJsonArray reversed;
		for (int i = jsonMessages.size() - 1; i >= 0; --i) {
			reversed.append(jsonMessages[i]);
		}
		QJsonObject root;
		root[u"chat_id"_q] = static_cast<double>(chatId);
		root[u"chat_name"_q] = AgentFacingName(peer);
		root[u"messages"_q] = reversed;
		root[u"next_offset_id"_q] = lastId;
		if (!grepJobId.isEmpty()) {
			root[u"grep_job_id"_q] = grepJobId;
		}
		if (!CrawlerSessionId.isEmpty()) {
			root[u"session_id"_q] = CrawlerSessionId;
		}
		const auto weak = base::make_weak(session.get());
		const auto jid = grepJobId;
		root[u"account_id"_q] = static_cast<double>(qint64(session->uniqueId()));
		Mimicry::Rpc::Call(u"crawler.submit"_q, root, [=](QJsonValue result, QString error) {
			if (!error.isEmpty() || !result.isObject()) {
				LOG(("Mimicry RAG: crawler.submit failed: %1").arg(error.isEmpty() ? u"bad_response"_q : error));
				if (!jid.isEmpty()) {
					ActiveGrepCrawlJobs.fetch_sub(1);
				} else {
					RagSyncInProgress = false;
					DrainPendingCheckAndSync();
				}
				return;
			}
			if (const auto s = weak.get()) {
				OnCrawlerSubmitReply(not_null(s), result.toObject(), jid);
			} else {
				if (!jid.isEmpty()) {
					ActiveGrepCrawlJobs.fetch_sub(1);
				} else {
					RagSyncInProgress = false;
					DrainPendingCheckAndSync();
				}
			}
		});
	}).fail([=](const MTP::Error &error) {
		const auto type = error.type();
		if (type.startsWith(u"FLOOD_WAIT_"_q)) {
			const auto m = kFloodWaitRegex.match(type);
			const int secs = m.hasMatch() ? m.captured(1).toInt() : 30;
			LOG(("Mimicry RAG: FLOOD_WAIT %1s, retrying fetch for chat %2").arg(secs).arg(chatId));
			const auto weak = base::make_weak(session.get());
			const auto jid = grepJobId;
			QTimer::singleShot(secs * 1000, [=] {
				if (const auto s = weak.get()) {
					DoCrawlerFetch(not_null(s), chatId, peer->name(), offsetId, limit, jid);
				} else if (!jid.isEmpty()) {
					ActiveGrepCrawlJobs.fetch_sub(1);
				} else {
					RagSyncInProgress = false;
					DrainPendingCheckAndSync();
				}
			});
			return;
		}
		LOG(("Mimicry RAG: GetHistory failed for chat %1: %2, skipping").arg(chatId).arg(type));
		SubmitEmptyAndContinue(session, chatId, peer->name(), grepJobId);
	}).send();
}

void OnCrawlerSubmitReply(
		not_null<Main::Session*> session,
		const QJsonObject &obj,
		const QString &grepJobId) {
	const auto cmd = obj[u"command"_q].toString();
	// chat_id/offset_id are 64-bit; toInt() truncates Telegram channel IDs
	const auto chatId = [&] {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
		return obj[u"chat_id"_q].toInteger(0);
#else
		return static_cast<qint64>(obj[u"chat_id"_q].toDouble(0));
#endif
	}();
	const auto offsetId = [&] {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
		return obj[u"offset_id"_q].toInteger(0);
#else
		return static_cast<qint64>(obj[u"offset_id"_q].toDouble(0));
#endif
	}();
	const auto limit = obj[u"limit"_q].toInt(100);
	const auto sleepSeconds = obj[u"sleep_seconds"_q].toInt(0);

	// Every response carries profile state. Prefer profiled_chat_ids (new
	// field, authoritative); fall back to contact_ids (legacy, same data).
	auto profiledArr = obj[u"profiled_chat_ids"_q].toArray();
	if (profiledArr.isEmpty()) {
		profiledArr = obj[u"contact_ids"_q].toArray();
	}
	if (!profiledArr.isEmpty()) {
		auto dat = LoadProfileGroupingState(qint64(session->uniqueId()));
		bool touched = false;
		for (const auto &v : profiledArr) {
			const auto id = static_cast<qint64>(v.toDouble());
			if (id <= 0) continue;
			if (!dat.contains(id)) dat[id] = { 0, 0 };
			if (dat[id].P != 1) {
				dat[id].P = 1;
				touched = true;
			}
		}
		if (touched) {
			SaveProfileGroupingState(dat, qint64(session->uniqueId()));
		}
	}

	if (cmd == u"done"_q) {
		if (grepJobId.isEmpty()) {
			RagSyncInProgress = false;
			LOG(("Mimicry RAG: Sync finished"));
			DrainPendingCheckAndSync();
		} else {
			ActiveGrepCrawlJobs.fetch_sub(1);
			LOG(("Mimicry RAG: Grep job %1 finished").arg(grepJobId));
			LogSyncPhase(SyncTelemetryPhase::Idle);
			// Re-run check (profiles → shards → groups) after grep; also drains any
			// deferred SyncForChatIds / CheckAndSync queued while this job ran.
			QueuePendingCheckAndSync(not_null(session));
			DrainPendingCheckAndSync();
		}
		return;
	}
	if (cmd == u"wait"_q) {
		const auto weak = base::make_weak(session.get());
		const auto jid = grepJobId;
		QTimer::singleShot(sleepSeconds * 1000, [=] {
			if (const auto s = weak.get()) {
				Context::RequestNextCrawlerCommand(not_null(s), jid);
			} else if (!jid.isEmpty()) {
				ActiveGrepCrawlJobs.fetch_sub(1);
			} else {
				RagSyncInProgress = false;
				DrainPendingCheckAndSync();
			}
		});
		return;
	}
	if (cmd == u"fetch"_q) {
		const auto chatName = obj[u"chat_name"_q].toString();
		DoCrawlerFetch(session, chatId, chatName, offsetId, limit, grepJobId);
		return;
	}
	LOG(("Mimicry RAG: Unknown submit command: %1").arg(cmd));
	if (grepJobId.isEmpty()) {
		RagSyncInProgress = false;
		DrainPendingCheckAndSync();
	} else {
		ActiveGrepCrawlJobs.fetch_sub(1);
	}
}

void ExecuteCheckAndSyncBody(not_null<Main::Session*> session) {
	const auto shardIds = ScanShardIds(qint64(session->uniqueId()));
	auto dat = LoadProfileGroupingState(qint64(session->uniqueId()));

	QSet<qint64> dialogIds;
	QHash<qint64, bool> eligibleSocial;
	QHash<qint64, qint64> dialogNewestTs;       // newest non-service text ts per dialog
	QHash<qint64, bool> dialogBlocksScanned;    // whether we actually walked loaded blocks
	QHash<qint64, bool> dialogIsSpammy;         // noisy heuristic per dialog
	ForEachDialogHistory(session, [&](not_null<History*> h) {
		const auto ctx = CollectPeerInfo(h->peer.get());
		if (!ctx) {
			return;
		}
		const auto id = static_cast<qint64>(ctx->id.value);
		if (Mimicry::Excluded::IsExcluded(id)) {
			return;
		}
		dialogIds.insert(id);
		eligibleSocial.insert(
			id,
			PeerEligibleForSocialGroupAssignment(h->peer.get()));
		// Newest user-visible-text timestamp. Walk loaded blocks in reverse
		// and take the first message whose originalText is non-empty — this
		// skips service actions (joined / left / pinned / etc.) that never
		// produce sealable chunks. Without this, the service-message ts
		// inflates newestTs past lastSealedTs forever and step 2 re-queues
		// the chat on every pass.
		qint64 newestTs = 0;
		bool blocksScanned = false;
		for (auto blockIt = h->blocks.rbegin();
				blockIt != h->blocks.rend() && newestTs == 0;
				++blockIt) {
			const auto block = blockIt->get();
			for (auto msgIt = block->messages.rbegin();
					msgIt != block->messages.rend();
					++msgIt) {
				blocksScanned = true;
				const auto item = msgIt->get()->data();
				if (item->originalText().text.isEmpty()) {
					continue;
				}
				newestTs = qint64(item->date());
				break;
			}
		}
		// History not loaded locally (empty blocks) — fall back to the
		// dialog-list preview timestamp so we don't misclassify a chat we
		// simply haven't opened yet.
		if (newestTs == 0 && !blocksScanned) {
			if (const auto last = h->lastMessage()) {
				newestTs = qint64(last->date());
			}
		}
		dialogNewestTs.insert(id, newestTs);
		dialogBlocksScanned.insert(id, blocksScanned);
		// Capture spammy heuristic.
		const auto typeLower = ctx->type.toLower();
		const auto members = ctx->memberCount >= 0 ? ctx->memberCount : 0;
		dialogIsSpammy.insert(id, Mimicry::Sync::IsSpammyPeerHint(typeLower, members));
	});

	{
		QMap<qint64, Mimicry::Sync::ChatAux> auxMap;
		Mimicry::Sync::LoadAux(auxMap);
		bool touched = false;
		for (auto it = dialogIsSpammy.begin(); it != dialogIsSpammy.end(); ++it) {
			const auto id = it.key();
			if (!it.value()) {
				continue;
			}
			auto &a = auxMap[id];
			a.chatId = id;
			if (!(a.flags & Mimicry::Sync::kAuxFlagSpammy)) {
				a.flags |= Mimicry::Sync::kAuxFlagSpammy;
				touched = true;
			}
		}
		if (touched) {
			Mimicry::Sync::SaveAux(auxMap);
		}
	}

	QSet<qint64> needsShard;
	QSet<qint64> needsProfile;
	bool needsGroups = false;

	for (const auto id : dialogIds) {
		if (!shardIds.contains(id)) {
			needsShard.insert(id);
		} else {
			if (!dat.contains(id)) dat[id] = { 0, 0 };
			if (dat[id].P == 0) needsProfile.insert(id);
			if (dat[id].P == 1 && dat[id].G == 0) {
				if (eligibleSocial.value(id, false)) {
					needsGroups = true;
				}
			}
		}
	}

	{
		bool datTouched = false;
		for (const auto id : dialogIds) {
			if (!shardIds.contains(id)) {
				continue;
			}
			if (eligibleSocial.value(id, false)) {
				continue;
			}
			if (!dat.contains(id)) {
				continue;
			}
			if (dat[id].P == 1 && dat[id].G == 0) {
				dat[id].G = 1;
				datTouched = true;
			}
		}
		if (datTouched) {
			SaveProfileGroupingState(dat, qint64(session->uniqueId()));
		}
	}

	QJsonArray planChats;
	for (const auto id : dialogIds) {
		if (!shardIds.contains(id)) continue;
		if (!eligibleSocial.value(id, false)) continue;
		if (dialogIsSpammy.value(id, false)) continue;
		{
			QMap<qint64, Mimicry::Sync::ChatAux> auxMap;
			Mimicry::Sync::LoadAux(auxMap);
			if (auxMap.contains(id) && (auxMap[id].flags & Mimicry::Sync::kAuxFlagSpammy)) {
				continue;
			}
		}
		const auto newestTs = dialogNewestTs.value(id, 0);
		const auto blocksScanned = dialogBlocksScanned.value(id, false);
		if (newestTs <= 0) continue;
		QJsonObject o;
		o[u"chat_id"_q] = static_cast<double>(id);
		o[u"newest_ts"_q] = static_cast<double>(newestTs);
		o[u"blocks_scanned"_q] = blocksScanned;
		o[u"spammy"_q] = false;
		planChats.append(o);
	}

	LOG(("Mimicry RAG: dialogs=%1 shards=%2 needsShard=%3 needsProfile=%4 needsGroups=%5 plan_incremental=%6")
		.arg(dialogIds.size()).arg(shardIds.size()).arg(needsShard.size())
		.arg(needsProfile.size()).arg(needsGroups).arg(planChats.size()));

	const bool moreAfterShard = !needsProfile.isEmpty() || needsGroups || !planChats.isEmpty();
	const bool moreAfterProfile = needsGroups || !planChats.isEmpty();
	const bool moreAfterGroups = !planChats.isEmpty();

	if (!needsShard.isEmpty()) {
		if (RagSyncInProgress) {
			QueuePendingCheckAndSync(session);
			return;
		}
		if (moreAfterShard) QueuePendingCheckAndSync(session);
		RagSyncInProgress = true;
		LogSyncPhase(SyncTelemetryPhase::Crawling);

		const auto weakPing = base::make_weak(session.get());
		QJsonObject statusRoot;
		statusRoot[u"account_id"_q] = static_cast<double>(qint64(session->uniqueId()));
		Mimicry::Rpc::Call(u"crawler.status"_q, statusRoot, [weakPing](QJsonValue result, QString error) {
			const auto sessionPtr = weakPing.get();
			if (!sessionPtr) {
				RagSyncInProgress = false;
				return;
			}
			if (!error.isEmpty() || !result.isObject()) {
				RagSyncInProgress = false;
				DrainPendingCheckAndSync();
				return;
			}
			const auto obj = result.toObject();
			if (obj[u"running"_q].toBool(false)) {
				LOG(("Mimicry RAG: server reports stale crawl, resetting"));
				QJsonObject resetRoot;
				resetRoot[u"account_id"_q] = static_cast<double>(qint64(sessionPtr->uniqueId()));
				Mimicry::Rpc::Call(u"crawler.reset"_q, resetRoot, [weakPing](QJsonValue, QString resetErr) {
					if (!resetErr.isEmpty()) {
						LOG(("Mimicry RAG: crawler.reset failed: %1").arg(resetErr));
					}
					if (const auto s = weakPing.get()) {
						Context::SyncGlobalRag(not_null(s));
					} else {
						RagSyncInProgress = false;
					}
				});
				return;
			}
			Context::SyncGlobalRag(not_null(sessionPtr));
		});
		return;
	}

	if (!needsProfile.isEmpty()) {
		if (moreAfterProfile) QueuePendingCheckAndSync(session);
		LOG(("Mimicry RAG: %1 chats have shards but need profiles — crawler will sync+profile")
			.arg(needsProfile.size()));
		Context::SyncGlobalRagForChatIds(session, QVector<qint64>(needsProfile.begin(), needsProfile.end()));
		return;
	}

	if (needsGroups) {
		if (ActiveGrepCrawlJobs.load() > 0) {
			QueuePendingCheckAndSync(session);
			return;
		}
		if (moreAfterGroups) QueuePendingCheckAndSync(session);
		Context::CheckAndAssignGroups(session);
		return;
	}

	if (!planChats.isEmpty()) {
		QJsonObject planRoot;
		planRoot[u"gap_threshold"_q] = static_cast<double>(Mimicry::Sync::kStreamGapThresholdSeconds);
		planRoot[u"chats"_q] = planChats;
		const auto weakSession = base::make_weak(session.get());
		planRoot[u"account_id"_q] = static_cast<double>(qint64(session->uniqueId()));
		Mimicry::Rpc::Call(u"rag.plan_incremental"_q, planRoot, [weakSession](QJsonValue result, QString error) {
			const auto s = weakSession.get();
			if (!s) {
				return;
			}
			if (!error.isEmpty() || !result.isObject()) {
				LOG(("Mimicry RAG: plan_incremental failed: %1").arg(error.isEmpty() ? u"bad_response"_q : error));
				return;
			}
			QVector<qint64> incrementalIds;
			for (const auto &v : result.toObject()[u"chat_ids"_q].toArray()) {
				const auto id = static_cast<qint64>(v.toDouble());
				if (id > 0) {
					incrementalIds.append(id);
				}
			}
			incrementalIds = Mimicry::Excluded::Filter(incrementalIds);
			if (incrementalIds.isEmpty()) {
				return;
			}
			LOG(("Mimicry RAG: incremental sync for %1 chats (new messages)")
				.arg(incrementalIds.size()));
			Context::SyncGlobalRagForChatIds(not_null(s), incrementalIds);
		});
		return;
	}
}

} // namespace detail

QString FilterSensitive(const QString &text) {
	return detail::FilterSensitiveText(QString(text));
}

void StartGrepCrawlJob(
		not_null<Main::Session*> session,
		const QJsonArray &chatsArr,
		const QString &jobId) {
	if (chatsArr.isEmpty() || jobId.isEmpty()) {
		return;
	}
	if (ActiveGrepCrawlJobs.load() > 0) {
		LOG(("Mimicry RAG: Grep job %1 skipped — another crawl is active").arg(jobId));
		detail::QueuePendingCheckAndSync(session);
		return;
	}
	ActiveGrepCrawlJobs.fetch_add(1);
	detail::LogSyncPhase(detail::SyncTelemetryPhase::Crawling);

	const auto acc = qint64(session->uniqueId());

	QJsonObject root;
	root[u"chats"_q] = chatsArr;
	root[u"grep_mode"_q] = true;
	root[u"max_messages_per_chat"_q] = 1000;
	root[u"grep_job_id"_q] = jobId;

	{
		const auto metaBlob = Context::StripClientLayer(u"meta.enc"_q, acc);
		if (!metaBlob.isEmpty()) {
			root[u"meta"_q] = QString::fromLatin1(metaBlob.toBase64());
		}
		const auto dat = detail::LoadProfileGroupingState(acc);
		QJsonArray skipIds;
		QJsonObject chatShards;
		const auto dir = QDir(Context::RagDirForAccount(acc));
		for (const auto &entry : dir.entryList({u"chat_*.enc"_q}, QDir::Files)) {
			auto name = entry;
			name.remove(0, 5);
			name.chop(4);
			bool ok = false;
			const auto id = name.toLongLong(&ok);
			if (!ok || id <= 0) {
				continue;
			}
			if (dat.contains(id) && dat[id].P == 1) {
				skipIds.append(static_cast<double>(id));
			} else {
				const auto blob = Context::StripClientLayer(entry, acc);
				if (!blob.isEmpty()) {
					chatShards[QString::number(id)] = QString::fromLatin1(blob.toBase64());
				}
			}
		}
		if (!skipIds.isEmpty()) {
			root[u"existing_shard_ids"_q] = skipIds;
		}
		if (!chatShards.isEmpty()) {
			root[u"chat_shards"_q] = chatShards;
		}
	}

	const auto weak = base::make_weak(session.get());
	const auto jid = jobId;
	root[u"account_id"_q] = static_cast<double>(qint64(session->uniqueId()));
	Mimicry::Rpc::Call(u"crawler.init"_q, root, [=](QJsonValue result, QString error) {
		if (const auto s = weak.get()) {
			if (!error.isEmpty() || !result.isObject()) {
				ActiveGrepCrawlJobs.fetch_sub(1);
				LOG(("Mimicry RAG: Grep job %1 init failed: %2").arg(jid).arg(error.isEmpty() ? u"bad_response"_q : error));
				return;
			}
			const auto obj = result.toObject();
			CrawlerSessionId = obj[u"session_id"_q].toString();
			LOG(("Mimicry RAG: Grep job %1 init OK (session %2)").arg(jid).arg(CrawlerSessionId.left(8)));
			Context::RequestNextCrawlerCommand(not_null(s), jid);
		} else {
			ActiveGrepCrawlJobs.fetch_sub(1);
		}
	});
}

void Context::SyncGlobalRagForChatIds(
		not_null<Main::Session*> session,
		const QVector<qint64> &chatIds) {
	const auto filtered = Mimicry::Excluded::Filter(chatIds);
	if (filtered.isEmpty()) {
		return;
	}
	crl::on_main(session, [=] {
		const auto allChats = detail::CollectChatMetaList(session);
		const auto requested = QSet<qint64>(filtered.begin(), filtered.end());

		QJsonArray chatsArr;
		for (const auto &v : allChats) {
			const auto o = v.toObject();
			const auto id = static_cast<qint64>(o[u"chat_id"_q].toDouble());
			if (requested.contains(id)) {
				chatsArr.append(v);
			}
		}
		if (chatsArr.isEmpty()) {
			LOG(("Mimicry RAG: SyncForChatIds: none of %1 IDs found in dialog list").arg(filtered.size()));
			return;
		}

		if (ActiveGrepCrawlJobs.load() > 0) {
			LOG(("Mimicry RAG: SyncForChatIds: deferring %1 chats — crawl already active").arg(chatsArr.size()));
			detail::QueuePendingCheckAndSync(session);
			return;
		}

		ActiveGrepCrawlJobs.fetch_add(1);
		detail::LogSyncPhase(detail::SyncTelemetryPhase::Crawling);

		const auto jobId = QUuid::createUuid().toString(QUuid::WithoutBraces);

		// Noisy-group cap: when all target chats are spammy, use a smaller cap.
		// This happens when the agent greps into a noisy chat specifically.
		bool allNoisy = true;
		for (const auto &v : chatsArr) {
			const auto o = v.toObject();
			const auto type = o[u"type"_q].toString().toLower();
			const auto members = o[u"total_members"_q].toInt(0);
			if (!Mimicry::Sync::IsSpammyPeerHint(type, members)) {
				allNoisy = false;
				break;
			}
		}
		const auto perChatCap = allNoisy ? 300 : 1000;

		QJsonObject root;
		root[u"chats"_q] = chatsArr;
		root[u"grep_mode"_q] = true;
		root[u"max_messages_per_chat"_q] = perChatCap;
		root[u"grep_job_id"_q] = jobId;
		if (allNoisy) {
			root[u"noisy"_q] = true;
		}

		LOG(("Mimicry RAG: SyncForChatIds: %1 chats in one crawler job")
			.arg(chatsArr.size()));

		const auto weak = base::make_weak(session.get());
		const auto jid = jobId;
		root[u"account_id"_q] = static_cast<double>(qint64(session->uniqueId()));
		Mimicry::Rpc::Call(u"crawler.init"_q, root, [=](QJsonValue result, QString error) {
			if (const auto s = weak.get()) {
				if (!error.isEmpty() || !result.isObject()) {
					ActiveGrepCrawlJobs.fetch_sub(1);
					LOG(("Mimicry RAG: Grep job %1 init failed: %2").arg(jid).arg(error.isEmpty() ? u"bad_response"_q : error));
					return;
				}
				const auto obj = result.toObject();
				CrawlerSessionId = obj[u"session_id"_q].toString();
				LOG(("Mimicry RAG: Grep job %1 init OK (%2 chats, session %3)").arg(jid).arg(chatsArr.size()).arg(CrawlerSessionId.left(8)));
				Context::RequestNextCrawlerCommand(not_null(s), jid);
			} else {
				ActiveGrepCrawlJobs.fetch_sub(1);
			}
		});
	});
}

void Context::SyncGlobalRag(not_null<Main::Session*> session) {
	LOG(("Mimicry RAG: Starting sync"));

	crl::on_main(session, [=] {
		auto chatsArr = detail::CollectChatMetaList(session);

		if (chatsArr.isEmpty()) {
			LOG(("Mimicry RAG: No chats to sync."));
			RagSyncInProgress = false;
			detail::DrainPendingCheckAndSync();
			return;
		}

		QJsonObject root;
		root[u"chats"_q] = chatsArr;

		// Server reads RAG straight from disk; the only client-side hint is
		// which chat_ids already have a complete (shard + profile) on the
		// server side so they can be skipped this pass entirely.
		{
			const auto dat = detail::LoadProfileGroupingState(qint64(session->uniqueId()));
			QJsonArray skipIds;
			const auto dir = QDir(Context::RagDirForAccount(qint64(session->uniqueId())));
			for (const auto &entry : dir.entryList({u"chat_*.enc"_q}, QDir::Files)) {
				auto name = entry;
				name.remove(0, 5);
				name.chop(4);
				bool ok = false;
				const auto id = name.toLongLong(&ok);
				if (!ok || id <= 0) continue;
				if (dat.contains(id) && dat[id].P == 1) {
					skipIds.append(static_cast<double>(id));
				}
			}
			if (!skipIds.isEmpty()) {
				root[u"existing_shard_ids"_q] = skipIds;
			}
			LOG(("Mimicry RAG: syncing %1 chats (server skips %2 with shard+profile)")
				.arg(chatsArr.size()).arg(skipIds.size()));
		}
		const auto weak = base::make_weak(session.get());
		root[u"account_id"_q] = static_cast<double>(qint64(session->uniqueId()));
		Mimicry::Rpc::Call(u"crawler.init"_q, root, [=](QJsonValue result, QString error) {
			if (const auto s = weak.get()) {
				if (!error.isEmpty() || !result.isObject()) {
					LOG(("Mimicry RAG: Crawler init failed: %1").arg(error.isEmpty() ? u"bad_response"_q : error));
					RagSyncInProgress = false;
					detail::DrainPendingCheckAndSync();
					return;
				}
				const auto obj = result.toObject();
				CrawlerSessionId = obj[u"session_id"_q].toString();
				LOG(("Mimicry RAG: Crawler init OK (session %1), requesting first command.").arg(CrawlerSessionId.left(8)));
				Context::RequestNextCrawlerCommand(not_null(s), QString());
			} else {
				RagSyncInProgress = false;
			}
		});
	});
}

void Context::RequestNextCrawlerCommand(
		not_null<Main::Session*> session,
		const QString &grepJobId) {
	QJsonObject params;
	if (!grepJobId.isEmpty()) {
		params[u"grep_job_id"_q] = grepJobId;
	}
	if (!CrawlerSessionId.isEmpty()) {
		params[u"session_id"_q] = CrawlerSessionId;
	}
	const auto weak = base::make_weak(session.get());
	const auto jid = grepJobId;
	params[u"account_id"_q] = static_cast<double>(qint64(session->uniqueId()));
	Mimicry::Rpc::Call(u"crawler.next"_q, params, [=](QJsonValue result, QString error) {
		if (!error.isEmpty() || !result.isObject()) {
			LOG(("Mimicry RAG: crawler.next failed: %1").arg(error.isEmpty() ? u"bad_response"_q : error));
			if (!jid.isEmpty()) {
				ActiveGrepCrawlJobs.fetch_sub(1);
			} else {
				RagSyncInProgress = false;
				detail::DrainPendingCheckAndSync();
			}
			return;
		}
		const auto s = weak.get();
		if (!s) {
			if (!jid.isEmpty()) {
				ActiveGrepCrawlJobs.fetch_sub(1);
			} else {
				RagSyncInProgress = false;
			}
			return;
		}
		const auto session = not_null(s);

		const auto obj = result.toObject();
		const auto cmd = obj[u"command"_q].toString();
		const auto chatId = [&] {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
			return obj[u"chat_id"_q].toInteger(0);
#else
			return static_cast<qint64>(obj[u"chat_id"_q].toDouble(0));
#endif
		}();
		const auto offsetId = [&] {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
			return obj[u"offset_id"_q].toInteger(0);
#else
			return static_cast<qint64>(obj[u"offset_id"_q].toDouble(0));
#endif
		}();
		const auto limit = obj[u"limit"_q].toInt(100);
		const auto sleepSeconds = obj[u"sleep_seconds"_q].toInt(0);

		// Every response carries profile state. Prefer profiled_chat_ids (new
		// field); fall back to contact_ids for older server responses.
		auto profiledArr = obj[u"profiled_chat_ids"_q].toArray();
		if (profiledArr.isEmpty()) {
			profiledArr = obj[u"contact_ids"_q].toArray();
		}
		if (!profiledArr.isEmpty()) {
			auto dat = detail::LoadProfileGroupingState(qint64(session->uniqueId()));
			const auto groupsObj = obj[u"contact_groups"_q].toObject();
			bool touched = false;
			for (const auto &v : profiledArr) {
				const auto id = static_cast<qint64>(v.toDouble());
				if (id <= 0) continue;
				if (!dat.contains(id)) dat[id] = { 0, 0 };
				if (dat[id].P != 1) {
					dat[id].P = 1;
					touched = true;
				}
				const auto group = groupsObj[QString::number(id)].toString();
				if (!group.isEmpty() && group != u"none"_q && group != u"unknown"_q) {
					if (dat[id].G != 1) {
						dat[id].G = 1;
						touched = true;
					}
				}
			}
			if (touched) {
				detail::SaveProfileGroupingState(dat, qint64(session->uniqueId()));
			}
		}
		if (cmd == u"done"_q) {
			if (jid.isEmpty()) {
				RagSyncInProgress = false;
				LOG(("Mimicry RAG: Global sync finished"));
				const auto weakDone = weak;
				QTimer::singleShot(2000, [weakDone] {
					if (const auto s = weakDone.get()) {
						Context::CheckAndSync(not_null(s));
					}
				});
			} else {
				ActiveGrepCrawlJobs.fetch_sub(1);
				LOG(("Mimicry RAG: Grep job %1 finished").arg(jid));
				detail::LogSyncPhase(detail::SyncTelemetryPhase::Idle);
			}
			return;
		}
		if (cmd == u"wait"_q) {
			LOG(("Mimicry RAG: Crawler wait %1s").arg(sleepSeconds));
			const auto w = weak;
			QTimer::singleShot(sleepSeconds * 1000, [=] {
				if (const auto s2 = w.get()) {
					Context::RequestNextCrawlerCommand(not_null(s2), jid);
				} else if (!jid.isEmpty()) {
					ActiveGrepCrawlJobs.fetch_sub(1);
				} else {
					RagSyncInProgress = false;
					detail::DrainPendingCheckAndSync();
				}
			});
			return;
		}
		if (cmd == u"fetch"_q) {
			const auto chatName = obj[u"chat_name"_q].toString();
			detail::DoCrawlerFetch(session, chatId, chatName, offsetId, limit, jid);
			return;
		}
		LOG(("Mimicry RAG: Unknown crawler command: %1").arg(cmd));
		if (!jid.isEmpty()) {
			ActiveGrepCrawlJobs.fetch_sub(1);
		} else {
			RagSyncInProgress = false;
			detail::DrainPendingCheckAndSync();
		}
	});
}
namespace {
qint64 _historyClearedInstalledFor = 0;
bool _serverSessionResetDone = false;
bool _serverProcessStarted = false;

void EnsureSessionInitialized(not_null<Main::Session*> session) {
	// Idempotent: safe to call from every sync entry point.

	// One-shot per process: bring the local Python agent server up and wire
	// the RPC line/exit handlers BEFORE issuing any RPC calls. Subsequent
	// calls (across account switches, etc.) are no-ops thanks to the flag.
	if (!_serverProcessStarted) {
		_serverProcessStarted = true;
		Mimicry::Rpc::Initialize();
		Mimicry::ServerProcess::Instance().start();
		QObject::connect(
			QCoreApplication::instance(),
			&QCoreApplication::aboutToQuit,
			QCoreApplication::instance(),
			[] {
				Mimicry::Rpc::Shutdown();
				Mimicry::ServerProcess::DestroyInstance();
			});
	}

	const auto accountId = qint64(session->uniqueId());
	Context::SetActiveAccount(accountId);
	if (_historyClearedInstalledFor != accountId) {
		_historyClearedInstalledFor = accountId;
		session->data().historyCleared(
		) | rpl::on_next([](not_null<const History*> h) {
			const auto chatId = qint64(h->peer->id.value);
			Context::NotifyChatRemoved(
				chatId,
				qint64(h->peer->session().uniqueId()));
		}, session->lifetime());
	}
	if (!_serverSessionResetDone) {
		_serverSessionResetDone = true;
		Context::ResetServerSession(nullptr);
	}
}
} // namespace

void Context::CheckAndSync(
		not_null<Main::Session*> session,
		Fn<void(bool pingSucceeded)> pingHook) {
	EnsureSessionInitialized(session);

	detail::LogSyncPhase(detail::SyncTelemetryPhase::PingWait);
	const auto weak = base::make_weak(session.get());
	const auto hook = std::move(pingHook);
	Mimicry::Sync::PingServer(nullptr, [weak, hook](bool ok) {
		const auto session = weak.get();
		if (!session) {
			return;
		}
		if (hook) {
			hook(ok);
		}
		if (!ok) {
			LOG(("Mimicry RAG: server ping failed; retry in 30s"));
			QTimer::singleShot(30000, QCoreApplication::instance(), [weak] {
				if (const auto s = weak.get()) {
					Context::CheckAndSync(not_null(s));
				}
			});
			return;
		}
		detail::LogSyncPhase(detail::SyncTelemetryPhase::CheckBody);
		SyncModels(nullptr);
		if (RagSyncInProgress) {
			detail::QueuePendingCheckAndSync(not_null(session));
			return;
		}
		detail::ExecuteCheckAndSyncBody(not_null(session));
	});
}

QVector<ChatMessage> Context::gather(
		not_null<History*> history,
		int limit) {
	QVector<ChatMessage> result;
	result.reserve(limit);

	for (auto blockIt = history->blocks.rbegin();
			blockIt != history->blocks.rend() && result.size() < limit;
			++blockIt) {
		const auto block = blockIt->get();
		for (auto msgIt = block->messages.rbegin();
				msgIt != block->messages.rend() && result.size() < limit;
				++msgIt) {
			const auto element = msgIt->get();
			const auto item = element->data();
			const auto &text = item->originalText();
			if (text.text.isEmpty()) {
				continue;
			}
			ChatMessage msg;
			msg.text = text.text;
			msg.outgoing = item->out();
			msg.sender = item->from()->name();
			msg.username = item->from()->username();
			msg.timestamp = base::unixtime::parse(item->date());
			result.push_back(std::move(msg));
		}
	}

	std::reverse(result.begin(), result.end());
	return result;
}

QString Context::format(const QVector<ChatMessage> &messages) {
	QString result;
	result.reserve(messages.size() * 150);
	for (const auto &msg : messages) {
		const auto time = msg.timestamp.toString(u"yyyy-MM-dd HH:mm"_q);
		const auto userTag = msg.username.isEmpty()
			? QString()
			: u" (@%1)"_q.arg(msg.username);
		const auto direction = msg.outgoing ? u" [you]"_q : QString();
		result += u"[%1] %2%3%4: %5\n"_q
			.arg(time, msg.sender, userTag, direction, msg.text);
	}
	return result;
}

QString Context::peerName(not_null<History*> history) {
	return AgentFacingName(history->peer);
}

bool Context::FilterSensitiveData = true;

void Context::FetchKnownChatIds(Fn<void(QSet<qint64> ids)> callback) {
	Mimicry::Rpc::Call(u"rag.known_chats"_q, {}, [callback](QJsonValue result, QString error) {
		QSet<qint64> ids;
		if (!error.isEmpty() || !result.isObject()) {
			if (callback) callback(ids);
			return;
		}
		const auto arr = result.toObject()[u"chat_ids"_q].toArray();
		for (const auto &v : arr) {
			ids.insert(static_cast<qint64>(v.toDouble(0)));
		}
		if (callback) callback(ids);
	});
}

void Context::SendMessageToChat(
		not_null<Main::Session*> session,
		uint64 chatId,
		const QString &chatName,
		const QString &text,
		Fn<void(bool ok, const QString &info)> callback) {
	if (text.isEmpty()) {
		if (callback) callback(false, u"Empty message"_q);
		return;
	}
	crl::on_main(session, [=] {
		const auto peerId = PeerId(PeerIdHelper(static_cast<BareId>(chatId)));
		const auto peer = session->data().peer(peerId);
		const auto history = session->data().history(peer);

		auto action = Api::SendAction(history);
		action.clearDraft = false;
		auto message = Api::MessageToSend(std::move(action));
		message.textWithTags = { text, {} };
		session->api().sendMessage(std::move(message));

		LOG(("Mimicry: Message sent to %1").arg(chatName));
		if (callback) callback(true, chatName);
	});
}

void Context::NotifyMessageEdited(
		not_null<PeerData*> peer,
		TimeId timestamp,
		const QString &oldText,
		const QString &newText) {
	if (oldText.isEmpty()) return;
	if (Mimicry::Excluded::IsExcluded(static_cast<qint64>(peer->id.value))) {
		return;
	}

	QJsonObject root;
	root[u"action"_q] = u"edit"_q;
	root[u"chat_id"_q] = static_cast<double>(peer->id.value);
	root[u"timestamp"_q] = static_cast<double>(timestamp);
	root[u"old_text"_q] = detail::FilterSensitiveText(oldText);
	root[u"new_text"_q] = detail::FilterSensitiveText(newText);
	root[u"sender"_q] = u"You"_q;
	root[u"account_id"_q] = static_cast<double>(qint64(peer->session().uniqueId()));

	Mimicry::Rpc::Call(u"rag.mutate"_q, root, [](QJsonValue, QString error) {
		if (error.isEmpty()) {
			LOG(("Mimicry RAG: Edit mutation OK"));
		} else {
			LOG(("Mimicry RAG: Edit mutation failed: %1").arg(error));
		}
	});
}

namespace {
std::atomic<qint64> _activeAccount{ 0 };
} // namespace

void Context::SetActiveAccount(qint64 accountIndex) {
	const auto prev = _activeAccount.exchange(accountIndex);
	if (prev != accountIndex) {
		Mimicry::Sync::ResetForAccountSwitch();
		QJsonObject p;
		p[u"account_id"_q] = static_cast<double>(accountIndex);
		// Absolute path to the per-account data directory. The local
		// Python server reads/writes shards (and the per-account
		// mimicry.key) directly from here.
		p[u"rag_dir"_q] = QDir::toNativeSeparators(RagDir());
		Mimicry::Rpc::Call(u"session.set_active_account"_q, p, nullptr);
	}
}

qint64 Context::ActiveAccount() {
	return _activeAccount.load();
}

namespace {
// Detect and wipe legacy-pattern *files* directly under mimicry_rag/ root. Runs
// once per process at the first RagDir() call — on fresh installs it's a no-op,
// on upgrades from 0.31a it removes the old per-install layout (loose shards,
// dat files, stale key, global meta/aux) so the new per-account layout starts
// clean.
//
// IMPORTANT: subdirectories at the root are NEVER touched. The only legacy
// pattern was loose files at root (chat_*.enc, mimicry.key, meta.enc,
// rag_aux.bin, mimicry_contacts.dat). Anything that's a directory is part
// of the current layout — account_<id>/ for the server, chats/ for the
// client's sidebar conversations, and any future per-feature directories.
std::atomic<bool> _legacyRootWiped{ false };

void MaybeWipeLegacyRoot(const QString &base) {
	if (_legacyRootWiped.exchange(true)) {
		return;
	}
	QDir dir(base);
	if (!dir.exists()) {
		return;
	}
	const auto entries = dir.entryInfoList(
		QDir::NoDotAndDotDot | QDir::Files);
	int removed = 0;
	for (const auto &info : entries) {
		// Loose file at root is legacy — chat_*.enc, mimicry.key,
		// mimicry_contacts.dat, meta.enc, rag_aux.bin, etc.
		QFile::remove(info.absoluteFilePath());
		++removed;
	}
	if (removed > 0) {
		LOG(("Mimicry RAG: wiped %1 legacy root files (pre-per-account layout)").arg(removed));
	}
}
} // namespace

QString Context::RagDirForAccount(qint64 acc) {
	const auto base = QCoreApplication::applicationDirPath() + u"/mimicry_rag"_q;
	QDir().mkpath(base);
	MaybeWipeLegacyRoot(base);
	Assert(acc > 0);
	const auto dir = base + u"/account_%1"_q.arg(acc);
	QDir().mkpath(dir);
	return dir;
}

namespace {
// Resolve the UI's active account, lazily routing through SetActiveAccount the
// first time (so the server's `session.set_active_account` RPC fires and the
// data_root gets set). Going through SetActiveAccount rather than claiming the
// slot directly is deliberate: a bare compare_exchange would make the later
// SetActiveAccount(accountId) from EnsureSessionInitialized no-op, leaving the
// server with no data_root and every grep returning empty.
[[nodiscard]] qint64 ResolveActiveAccount() {
	auto acc = _activeAccount.load();
	if (acc <= 0 && Core::App().domain().started()) {
		if (const auto session = Core::App().domain().active().maybeSession()) {
			Context::SetActiveAccount(qint64(session->uniqueId()));
			acc = _activeAccount.load();
		}
	}
	Assert(acc > 0);
	return acc;
}
} // namespace

QString Context::RagDir() {
	return RagDirForAccount(ResolveActiveAccount());
}

QString Context::EnsureRagKeyForAccount(qint64 acc) {
	const auto path = RagDirForAccount(acc) + u"/mimicry.key"_q;
	QFile file(path);
	if (file.exists() && file.open(QIODevice::ReadOnly)) {
		const auto key = file.readAll().trimmed();
		file.close();
		if (key.size() == 44) {
			return QString::fromLatin1(key);
		}
		LOG(("Mimicry RAG: Invalid key file, regenerating"));
	}
	// Fernet key = url-safe base64 of 32 random bytes = exactly 44 chars with '=' padding.
	QByteArray raw(32, Qt::Uninitialized);
	for (int i = 0; i < 32; ++i) {
		raw[i] = static_cast<char>(QRandomGenerator::global()->bounded(256));
	}
	const auto key = raw.toBase64(QByteArray::Base64UrlEncoding);
	if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		file.write(key);
		file.close();
	}
	LOG(("Mimicry RAG: Generated new encryption key at %1").arg(path));
	return QString::fromLatin1(key);
}

QString Context::EnsureRagKey() {
	return EnsureRagKeyForAccount(ResolveActiveAccount());
}

QByteArray Context::ReadBlobFile(const QString &name, qint64 acc) {
	const auto dir = (acc > 0) ? RagDirForAccount(acc) : RagDir();
	QFile file(dir + u"/"_q + name);
	if (!file.exists()) return {};
	if (!file.open(QIODevice::ReadOnly)) return {};
	return file.readAll();
}

void Context::WriteBlobFile(const QString &name, const QByteArray &data, qint64 acc) {
	const auto dir = (acc > 0) ? RagDirForAccount(acc) : RagDir();
	QFile file(dir + u"/"_q + name);
	if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		file.write(data);
	}
}

QByteArray Context::StripClientLayer(const QString &filename, qint64 acc) {
	const auto raw = ReadBlobFile(filename, acc);
	if (raw.isEmpty()) return {};
	const auto key = ((acc > 0) ? EnsureRagKeyForAccount(acc) : EnsureRagKey()).toLatin1();
	return Fernet::Decrypt(key, raw);
}

QByteArray Context::WrapClientLayer(const QByteArray &serverEncBlob, qint64 acc) {
	if (serverEncBlob.isEmpty()) return {};
	const auto key = ((acc > 0) ? EnsureRagKeyForAccount(acc) : EnsureRagKey()).toLatin1();
	return Fernet::Encrypt(key, serverEncBlob);
}

void Context::SaveShardToDisk(const QString &filename, const QByteArray &serverEncBlob, qint64 acc) {
	if (serverEncBlob.isEmpty()) return;
	WriteBlobFile(filename, WrapClientLayer(serverEncBlob, acc), acc);
	LOG(("Mimicry RAG: Saved shard %1").arg(filename));
}

void Context::SyncModels(Fn<void(bool ok)> callback) {
	Mimicry::Rpc::Call(u"models.list"_q, {}, [callback](QJsonValue result, QString error) {
		if (!error.isEmpty() || !result.isObject()) {
			LOG(("Mimicry: SyncModels failed: %1").arg(error.isEmpty() ? u"bad_response"_q : error));
			if (callback) callback(false);
			return;
		}
		const auto doc = result.toObject();
		const auto arr = doc[u"models"_q].toArray();
		if (arr.isEmpty()) {
			LOG(("Mimicry: SyncModels returned empty list"));
			if (callback) callback(false);
			return;
		}

		const auto serverVer = doc[u"server_version"_q].toString();
		if (!serverVer.isEmpty()) {
			Core::App().settings().setMimicryServerVersion(serverVer);
		}

		const auto json = QString::fromUtf8(
			QJsonDocument(arr).toJson(QJsonDocument::Compact));
		Core::App().settings().setMimicryAvailableModels(json);
		Core::App().saveSettingsDelayed();

		QFile f(Context::RagDir() + u"/models.json"_q);
		if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			f.write(json.toUtf8());
		}

		LOG(("Mimicry: SyncModels OK, %1 models").arg(arr.size()));
		if (callback) callback(true);
	});
}

void Context::ShowModelsBox(not_null<Window::SessionController*> controller) {
	const auto modelsBox = [=](not_null<Ui::GenericBox*> mbox) {
		mbox->setTitle(rpl::single(Ui::Text::WithEntities(u"Select Models"_q)));

		struct ModelEntry {
			QString name;
			QString id;
			QString provider;
		};
		const auto loadModels = [] {
			auto models = std::make_shared<std::vector<ModelEntry>>();
			const auto raw = Core::App().settings().mimicryAvailableModels();
			if (!raw.isEmpty()) {
				const auto doc = QJsonDocument::fromJson(raw.toUtf8());
				for (const auto &v : doc.array()) {
					const auto obj = v.toObject();
					models->push_back({
						obj[u"name"_q].toString(),
						obj[u"id"_q].toString(),
						obj[u"provider"_q].toString(),
					});
				}
			}
			if (models->empty()) {
				models->push_back({u"GPT-4o mini"_q, u"gpt-4o-mini"_q, u"OpenAI"_q});
			}
			return models;
		};

		auto favs = std::make_shared<QStringList>(
			Core::App().settings().mimicryFavoriteModels());
		auto checks = std::make_shared<std::vector<Ui::Checkbox*>>();

		const auto populateChecks = [=] {
			const auto layout = mbox->verticalLayout();
			for (auto *cb : *checks) {
				cb->hide();
				delete cb;
			}
			checks->clear();

			const auto w = mbox->width();
			const auto allModels = loadModels();
			for (const auto &m : *allModels) {
				const auto isFav = favs->contains(m.id);
				auto *cb = Ui::CreateChild<Ui::Checkbox>(
					layout,
					m.name + u"  ("_q + m.provider + u")"_q,
					isFav,
					st::defaultBoxCheckbox);
				cb->resizeToWidth(w);
				const auto modelId = m.id;
				cb->checkedChanges() | rpl::on_next([favs, modelId](bool checked) {
					if (checked && !favs->contains(modelId)) {
						favs->append(modelId);
					} else if (!checked) {
						favs->removeAll(modelId);
					}
				}, mbox->lifetime());
				layout->add(object_ptr<Ui::RpWidget>::fromRaw(cb));
				checks->push_back(cb);
			}
			layout->resizeToWidth(w);
		};

		Ui::AddSkip(mbox->verticalLayout());
		populateChecks();
		Ui::AddSkip(mbox->verticalLayout());

		const auto oldRaw = std::make_shared<QString>(
			Core::App().settings().mimicryAvailableModels());
		const auto weak = QPointer<Ui::GenericBox>(mbox);
		Context::SyncModels([=](bool ok) {
			if (!ok || !weak) return;
			crl::on_main(weak, [=] {
				const auto newRaw = Core::App().settings().mimicryAvailableModels();
				if (newRaw == *oldRaw) return;
				*oldRaw = newRaw;
				populateChecks();
			});
		});

		mbox->addButton(rpl::single(u"Save"_q), [=] {
			Core::App().settings().setMimicryFavoriteModels(*favs);
			Core::App().saveSettingsDelayed();
			mbox->closeBox();
		});
		mbox->addButton(rpl::single(u"Cancel"_q), [=] {
			mbox->closeBox();
		});
	};
	controller->show(Box(modelsBox));
}

void Context::FetchAndProvideHistory(
		not_null<Main::Session*> session,
		qint64 chatId,
		int limit,
		const QString &date,
		const QString &rid) {
	if constexpr (kDebugMode) {
		LOG(("Mimicry DEV: FetchAndProvideHistory chat_id=%1 limit=%2 date=%3 rid=%4").arg(chatId).arg(limit).arg(date).arg(rid));
	}
	if (Mimicry::Excluded::IsExcluded(chatId)) {
		QJsonObject root;
		root[u"rid"_q] = rid;
		root[u"messages"_q] = QJsonArray();
		Mimicry::Rpc::Call(u"history.provide"_q, root, nullptr);
		return;
	}
	const auto peerId = PeerId(PeerIdHelper(static_cast<BareId>(chatId)));
	const auto peer = session->data().peer(peerId);

	int offsetDate = 0;
	int addOffset = 0;
	if (!date.isEmpty()) {
		const auto dt = QDateTime::fromString(date + u" 23:59:59"_q, u"yyyy-MM-dd HH:mm:ss"_q);
		if (dt.isValid()) {
			offsetDate = static_cast<int>(dt.toSecsSinceEpoch());
		}
	}

	session->api().request(MTPmessages_GetHistory(
		peer->input(),
		MTP_int(0),
		MTP_int(offsetDate),
		MTP_int(addOffset),
		MTP_int(limit),
		MTP_int(0),
		MTP_int(0),
		MTP_long(0)
	)).done([=](const MTPmessages_Messages &result) {
		const QVector<MTPMessage> *messageList = nullptr;
		result.match([&](const MTPDmessages_messagesNotModified &) {
		}, [&](const MTPDmessages_messages &d) {
			peer->owner().processUsers(d.vusers());
			peer->owner().processChats(d.vchats());
			messageList = &d.vmessages().v;
		}, [&](const MTPDmessages_messagesSlice &d) {
			peer->owner().processUsers(d.vusers());
			peer->owner().processChats(d.vchats());
			messageList = &d.vmessages().v;
		}, [&](const MTPDmessages_channelMessages &d) {
			peer->owner().processUsers(d.vusers());
			peer->owner().processChats(d.vchats());
			messageList = &d.vmessages().v;
		});

		QJsonArray jsonMessages;
		if (messageList) {
			for (const auto &message : *messageList) {
				message.match([&](const MTPDmessage &d) {
					QString text = qs(d.vmessage());
					QString mediaPlaceholder;
					if (const auto media = d.vmedia()) {
						mediaPlaceholder = media->match(
							[](const MTPDmessageMediaPhoto &) { return u"[image]"_q; },
							[&](const MTPDmessageMediaDocument &doc) {
								if (doc.is_voice()) return u"[audio]"_q;
								if (doc.is_video() || doc.is_round()) return u"[video]"_q;
								return u"[file]"_q;
							},
							[](const auto &) { return QString(); });
					}
					if (text.isEmpty() && mediaPlaceholder.isEmpty()) return;
					if (!mediaPlaceholder.isEmpty()) {
						text = text.isEmpty() ? mediaPlaceholder : (text + u" "_q + mediaPlaceholder);
					}
					text = detail::FilterSensitiveText(std::move(text));

					const auto isOut = (d.vflags().v & MTPDmessage::Flag::f_out) != 0;
					QString sender = isOut ? u"You"_q : QString();
					if (!isOut && d.vfrom_id()) {
						const auto fromPeerId = peerFromMTP(*d.vfrom_id());
						if (const auto fromPeer = peer->owner().peerLoaded(fromPeerId)) {
							sender = fromPeer->name();
						} else {
							sender = u"Peer"_q;
						}
					}
					if (sender.isEmpty()) sender = peer->name();

					QJsonObject msgObj;
					msgObj[u"timestamp"_q] = static_cast<double>(d.vdate().v);
					msgObj[u"sender"_q] = sender;
					msgObj[u"text"_q] = text;
					jsonMessages.append(msgObj);
				}, [](const MTPDmessageService &) {}, [](const MTPDmessageEmpty &) {});
			}
		}

		QJsonArray reversed;
		for (int i = jsonMessages.size() - 1; i >= 0; --i) {
			reversed.append(jsonMessages[i]);
		}

		QJsonObject root;
		root[u"rid"_q] = rid;
		root[u"messages"_q] = reversed;
		Mimicry::Rpc::Call(u"history.provide"_q, root, [=](QJsonValue, QString error) {
			if (error.isEmpty()) {
				LOG(("Mimicry: Provided history for chat %1").arg(chatId));
			} else {
				LOG(("Mimicry: history provide failed: %1").arg(error));
			}
		});
	}).fail([=](const MTP::Error &error) {
		LOG(("Mimicry: FetchAndProvideHistory failed for chat %1: %2").arg(chatId).arg(error.type()));
		QJsonObject root;
		root[u"rid"_q] = rid;
		root[u"messages"_q] = QJsonArray();
		Mimicry::Rpc::Call(u"history.provide"_q, root, nullptr);
	}).send();
}

void Context::NotifyMessageDeleted(
		not_null<PeerData*> peer,
		TimeId timestamp,
		const QString &text) {
	if (text.isEmpty()) return;
	if (Mimicry::Excluded::IsExcluded(static_cast<qint64>(peer->id.value))) {
		return;
	}

	QJsonObject root;
	root[u"action"_q] = u"delete"_q;
	root[u"chat_id"_q] = static_cast<double>(peer->id.value);
	root[u"timestamp"_q] = static_cast<double>(timestamp);
	root[u"old_text"_q] = detail::FilterSensitiveText(text);
	root[u"sender"_q] = u"You"_q;
	root[u"account_id"_q] = static_cast<double>(qint64(peer->session().uniqueId()));

	Mimicry::Rpc::Call(u"rag.mutate"_q, root, [](QJsonValue, QString error) {
		if (error.isEmpty()) {
			LOG(("Mimicry RAG: Delete mutation OK"));
		} else {
			LOG(("Mimicry RAG: Delete mutation failed: %1").arg(error));
		}
	});
}

void Context::CheckAndAssignGroups(not_null<Main::Session*> session) {
	static bool _groupsInProgress = false;
	if (_groupsInProgress) return;
	if (ActiveGrepCrawlJobs.load() > 0) return;

	const auto acc = qint64(session->uniqueId());
	const auto dat = detail::LoadProfileGroupingState(acc);
	bool hasUngrouped = false;
	detail::ForEachDialogHistory(session, [&](not_null<History*> h) {
		const auto ctx = detail::CollectPeerInfo(h->peer.get());
		if (!ctx) {
			return;
		}
		if (!detail::PeerEligibleForSocialGroupAssignment(h->peer.get())) {
			return;
		}
		const auto id = static_cast<qint64>(ctx->id.value);
		if (Mimicry::Excluded::IsExcluded(id)) {
			return;
		}
		if (dat.contains(id) && dat[id].P == 1 && dat[id].G == 0) {
			hasUngrouped = true;
		}
	});
	if (!hasUngrouped) return;

	LOG(("Mimicry RAG: profiles need groups, sending meta to server"));
	_groupsInProgress = true;

	const auto weakSession = base::make_weak(session.get());

	QJsonObject statusRoot;
	statusRoot[u"account_id"_q] = static_cast<double>(acc);
	Mimicry::Rpc::Call(u"groups.status"_q, statusRoot, [weakSession, acc](QJsonValue result, QString error) {
		if (!error.isEmpty() || !result.isObject()) {
			_groupsInProgress = false;
			return;
		}
		const auto pingObj = result.toObject();
		if (pingObj[u"running"_q].toBool(false)) {
			_groupsInProgress = false;
			return;
		}

		QJsonObject root;
		const auto metaBlob = StripClientLayer(u"meta.enc"_q, acc);
		if (!metaBlob.isEmpty()) {
			root[u"meta_blob"_q] = QString::fromLatin1(metaBlob.toBase64());
		}
		if (const auto s = weakSession.get()) {
			QJsonObject chatTypes;
			detail::ForEachDialogHistory(not_null(s), [&](not_null<History*> h) {
				const auto t = detail::MimicryChatTypeForApi(h->peer.get());
				if (t.isEmpty()) {
					return;
				}
				const auto ctx = detail::CollectPeerInfo(h->peer.get());
				if (!ctx) {
					return;
				}
				const auto cid = static_cast<qint64>(ctx->id.value);
				if (Mimicry::Excluded::IsExcluded(cid)) {
					return;
				}
				chatTypes[QString::number(cid)] = t;
			});
			if (!chatTypes.isEmpty()) {
				root[u"chat_types"_q] = chatTypes;
			}
		}

		const auto ws = weakSession;
		root[u"account_id"_q] = static_cast<double>(acc);
		Mimicry::Rpc::Call(u"groups.assign"_q, root, [ws, acc](QJsonValue assignResult, QString assignErr) {
			_groupsInProgress = false;
			if (!assignErr.isEmpty() || !assignResult.isObject()) return;

			const auto obj = assignResult.toObject();
			const auto status = obj[u"status"_q].toString();

			if (status == u"need_profiles"_q) {
				const auto missingArr = obj[u"missing_ids"_q].toArray();
				if (!missingArr.isEmpty()) {
					QVector<qint64> chatIds;
					for (const auto &v : missingArr) {
						const auto id = static_cast<qint64>(v.toDouble());
						if (id > 0) {
							chatIds.append(id);
						}
					}
					chatIds = Mimicry::Excluded::Filter(chatIds);
					if (!chatIds.isEmpty()) {
						LOG(("Mimicry RAG: %1 chats missing from meta — crawler will sync+profile them").arg(chatIds.size()));
						if (const auto s = ws.get()) {
							Context::SyncGlobalRagForChatIds(not_null(s), chatIds);
						}
					}
				}
				return;
			}

			const auto metaB64 = obj[u"meta_cipher_b64"_q].toString();
			if (!metaB64.isEmpty()) {
				SaveShardToDisk(u"meta.enc"_q, QByteArray::fromBase64(metaB64.toLatin1()), acc);
			}

			auto dat = detail::LoadProfileGroupingState(acc);
			const auto assignedArr = obj[u"assigned_ids"_q].toArray();
			for (const auto &v : assignedArr) {
				const auto id = static_cast<qint64>(v.toDouble());
				if (id > 0) {
					if (!dat.contains(id)) {
						dat[id] = { 1, 0 };
					}
					dat[id].G = 1;
				}
			}

			for (auto it = dat.begin(); it != dat.end(); ++it) {
				if (it.value().P == 1 && it.value().G == 0) {
					it.value().G = 1;
				}
			}

			detail::SaveProfileGroupingState(dat, acc);
			LOG(("Mimicry RAG: Groups assigned for %1 chats").arg(assignedArr.size()));
		});
	});
}

// ═══════════════════ V2 Sync (new queue-driven executor) ═══════════════════

void Context::RunSyncAllUnsynced(
		not_null<Main::Session*> session,
		Fn<void()> done) {
	// Two-step executor. Step 1 (completeness) and Step 2 (incremental) are
	// still implemented by ExecuteCheckAndSyncBody's existing machinery — which
	// already sequences shard → profile → group → incremental. The queue layer
	// wraps it so exactly one executes at a time with at most one waiting.
	//
	// The existing RagSyncInProgress gate is left alone so legacy call sites
	// that still reach ExecuteCheckAndSyncBody directly won't double-fire.

	EnsureSessionInitialized(session);

	Mimicry::Sync::NotifyLongSyncStart();

	// Note: ExecuteCheckAndSyncBody is currently fire-and-forget. We invoke it
	// on the main thread and signal done when the top-level crawler queue drains.
	// The existing RagSyncInProgress flag becomes a proxy for "executor active".
	const auto weak = base::make_weak(session.get());
	crl::on_main(session, [weak, done] {
		if (const auto s = weak.get()) {
			detail::ExecuteCheckAndSyncBody(not_null(s));
		}
		// Poll briefly for crawler completion — if not running, we're idle immediately.
		const auto onDone = [done] {
			Mimicry::Sync::NotifyLongSyncEnd();
			if (done) done();
		};
		if (!RagSyncInProgress) {
			onDone();
			return;
		}
		// Watch the RagSyncInProgress flag. When it drops, the event completes.
		auto *timer = new QTimer(QCoreApplication::instance());
		timer->setTimerType(Qt::CoarseTimer);
		QObject::connect(timer, &QTimer::timeout, [timer, onDone] {
			if (!RagSyncInProgress) {
				timer->stop();
				timer->deleteLater();
				onDone();
			}
		});
		timer->start(1000);
	});
}

void Context::RunGrepSyncForChat(
		not_null<Main::Session*> session,
		qint64 chatId,
		Fn<void()> done) {
	// Grep sync: targets a single chat, runs async in parallel.
	QVector<qint64> ids;
	ids.append(chatId);
	// Start a grep crawler job; when that job finishes the ActiveGrepCrawlJobs
	// counter decrements. We poll it briefly.
	SyncGlobalRagForChatIds(session, ids);

	const auto onDone = [done] {
		if (done) done();
	};
	if (ActiveGrepCrawlJobs.load() == 0) {
		// Already done (empty or skipped); call back next tick so the caller
		// finishes its stack before we proceed.
		QTimer::singleShot(0, QCoreApplication::instance(), onDone);
		return;
	}
	// Watch for grep job completion.
	auto *timer = new QTimer(QCoreApplication::instance());
	timer->setTimerType(Qt::CoarseTimer);
	QObject::connect(timer, &QTimer::timeout, [timer, onDone] {
		if (ActiveGrepCrawlJobs.load() == 0) {
			timer->stop();
			timer->deleteLater();
			onDone();
		}
	});
	timer->start(1000);
}

void Context::NotifyHistoryCleared(not_null<PeerData*> peer) {
	const auto chatId = static_cast<qint64>(peer->id.value);
	NotifyChatRemoved(chatId, qint64(peer->session().uniqueId()));
}

void Context::NotifyChatRemoved(qint64 chatId, qint64 acc) {
	if (chatId <= 0) return;

	// Client-side cleanup: remove shard file and aux entry.
	const auto shardName = u"chat_%1.enc"_q.arg(chatId);
	QFile::remove(((acc > 0) ? RagDirForAccount(acc) : RagDir()) + u"/"_q + shardName);
	Mimicry::Sync::RemoveAuxEntry(chatId);

	// Server-side purge.
	QJsonObject root;
	root[u"chat_id"_q] = static_cast<double>(chatId);
	if (acc > 0) {
		root[u"account_id"_q] = static_cast<double>(acc);
	}
	Mimicry::Rpc::Call(u"rag.purge_chat"_q, root, [chatId](QJsonValue, QString error) {
		if (error.isEmpty()) {
			LOG(("Mimicry RAG: purged chat %1").arg(chatId));
		}
	});
}

void Context::ResetServerSession(Fn<void(bool ok)> callback) {
	Mimicry::Rpc::Call(u"session.reset"_q, {}, [callback](QJsonValue, QString error) {
		const auto ok = error.isEmpty();
		if (callback) callback(ok);
	});
}

} // namespace Mimicry
