/*
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 */

/*
 * mod-temucraft-issues: the server half of the Temucraft Issue Reporter (client: TemucraftIssues.lua in
 * mod-temucraft-client-version, addon prefix TIR).
 *
 * The client sends its reports with the stock ReportBug / ReportSuggestion calls (CMSG_BUG), like Blizzard's PTR
 * addon FeedbackUI: the client itself writes the system block ("Username:\t...", "Auras:" ...) as the first string
 * and the addon's JSON as the second one; the core stores them as bugreport.content and bugreport.type. This module
 * takes CMSG_BUG over through ScriptMgr::CanPacketReceive (no core change), so it can
 *   - add what only the server knows to the JSON (account, realm, character guid, exact position, map, instance,
 *     zone / area ids, core revision), as more "key" : "value" pairs in FeedbackUI's style,
 *   - rate limit (Temucraft.Issues.RateLimit.*, per account; GMs are not limited),
 *   - store the row with its id known, so the client can be told "Report #<id> sent",
 *   - keep a status per report in mod_temucraft_issue_status (and bugreport.State, which Kitzunu's dashboard uses).
 * When reporting is off (Live without Temucraft.Issues.Enable) the packet goes to the core's own handler as before.
 *
 *   client: HELLO                         server: STATE~<on 0/1>~<button 0/1>
 *   (after a report)                      server: ACK~<id> | RATE~<seconds to wait> | OFF | ERR
 */
#include "Chat.h"
#include "ChatCommand.h"
#include "CommandScript.h"
#include "Config.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Timer.h"
#include "GitRevision.h"
#include "Log.h"
#include "Map.h"
#include "Opcodes.h"
#include "Player.h"
#include "PlayerScript.h"
#include "Realm.h"
#include "ScriptMgr.h"
#include "ServerScript.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "StringFormat.h"
#include "TemucraftAddonMessage.h"
#include "World.h"
#include "WorldPacket.h"
#include "WorldScript.h"
#include "WorldSession.h"
#include "utf8.h"
#include <algorithm>
#include <ctime>
#include <deque>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>

using namespace Acore::ChatCommands;

namespace
{
    constexpr char const* PREFIX = "TIR";
    constexpr size_t MAX_TYPE = 8000;      // the JSON; the client keeps it under ~5000 (the whole packet must stay < 10240)
    constexpr size_t MAX_CONTENT = 4096;   // the client's own block is at most 4096

    struct Config
    {
        bool enable = false;      // Temucraft.Issues.Enable (Live)
        bool ptr = false;         // Temucraft.PTR.Enable: always on on the PTR
        bool showButton = true;
        uint32 rateCount = 5;
        uint32 rateSeconds = 600;
        bool discord = false;
        std::string discordSource = "issues";
    } cfg;

    bool sHasStateColumn = false;
    bool sHasEventQueue = false;
    uint32 sLastId = 0;
    std::unordered_map<uint32, std::deque<uint32>> sSent;   // account -> times of its reports (game time, seconds)

    bool On() { return cfg.enable || cfg.ptr; }

    char const* const CATEGORIES[] = { "zone", "general", "feedback", "spell", "item", "quest", "creature" };

    bool KnownCategory(std::string const& c)
    {
        return std::find(std::begin(CATEGORIES), std::end(CATEGORIES), c) != std::end(CATEGORIES);
    }

    // invalid UTF-8 (a Windows user name in the client's code page, say) would make the insert fail
    std::string CleanUtf8(std::string const& text)
    {
        if (utf8::is_valid(text.begin(), text.end()))
            return text;
        std::string out;
        utf8::replace_invalid(text.begin(), text.end(), std::back_inserter(out), '?');
        return out;
    }

    std::string JsonEscape(std::string_view text)
    {
        std::string out;
        out.reserve(text.size());
        for (char c : text)
        {
            switch (c)
            {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': case '\r': case '\t': out += ' '; break;
                default:
                    if (static_cast<unsigned char>(c) >= 0x20)
                        out += c;
            }
        }
        return out;
    }

    // the value of "key" : "value" (FeedbackUI writes every value as a string), "" when not there
    std::string JsonField(std::string const& json, std::string_view key)
    {
        std::string needle = "\"" + std::string(key) + "\"";
        size_t at = 0;
        while ((at = json.find(needle, at)) != std::string::npos)
        {
            size_t p = at + needle.size();
            while (p < json.size() && json[p] == ' ') ++p;
            if (p < json.size() && json[p] == ':')
            {
                ++p;
                while (p < json.size() && json[p] == ' ') ++p;
                if (p >= json.size() || json[p] != '"')
                    return "";
                std::string out;
                for (++p; p < json.size() && json[p] != '"'; ++p)
                {
                    if (json[p] == '\\' && p + 1 < json.size())
                        ++p;
                    out += json[p];
                }
                return out;
            }
            at = p;
        }
        return "";
    }

    void Pair(std::string& out, std::string_view key, std::string_view value)
    {
        if (out.size() > 1)
            out += ",";
        out += "\"";
        out += key;
        out += "\" : \"";
        out += JsonEscape(value);
        out += "\"";
    }

    std::string ZoneName(uint32 zoneId)
    {
        AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zoneId);
        return zone ? zone->area_name[sWorld->GetDefaultDbcLocale()] : "";
    }

    // FeedbackUI's date format after its cleanup ("08/18/2025 14:35:32" with the slashes made spaces)
    std::string DateText(time_t when)
    {
        std::tm tm = Acore::Time::TimeBreakdown(when);
        return Acore::StringFormat("{:02} {:02} {:04} {:02}:{:02}:{:02}", tm.tm_mon + 1, tm.tm_mday, tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
    }

    // what the server knows, as more FeedbackUI-style pairs (added last: with duplicate keys MySQL keeps the last)
    std::string ServerPairs(Player* player)
    {
        std::string out = "{";
        Pair(out, "serverAccountId", std::to_string(player->GetSession()->GetAccountId()));
        Pair(out, "serverRealmId", std::to_string(realm.Id.Realm));
        Pair(out, "serverRealmType", cfg.ptr ? "PTR" : "Live");
        Pair(out, "serverCharacterGuid", std::to_string(player->GetGUID().GetCounter()));
        Pair(out, "serverCharacterName", player->GetName());
        Pair(out, "serverMap", std::to_string(player->GetMapId()));
        Pair(out, "serverInstanceId", std::to_string(player->GetInstanceId()));
        Pair(out, "serverZoneId", std::to_string(player->GetZoneId()));
        Pair(out, "serverAreaId", std::to_string(player->GetAreaId()));
        Pair(out, "serverPosition", Acore::StringFormat("{:.3f} {:.3f} {:.3f}, {:.3f}", player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetOrientation()));
        if (Unit* target = player->GetSelectedUnit())
        {
            Pair(out, "serverTargetGuid", target->GetGUID().ToString());
            Pair(out, "serverTargetEntry", std::to_string(target->GetEntry()));
        }
        Pair(out, "serverCoreRevision", GitRevision::GetHash());
        Pair(out, "serverTime", DateText(GameTime::GetGameTime().count()));
        return out.substr(1);   // without the "{"
    }

    // a report that isn't JSON (not our client): made into one in FeedbackUI's format around its text
    std::string WrapPlainText(Player* player, uint32 suggestion, std::string const& text)
    {
        std::string out = "{";
        Pair(out, "feedbacktype", suggestion ? "1" : "0");
        Pair(out, "text", text);
        Pair(out, "name", player->GetName());
        Pair(out, "realm", realm.Name);
        Pair(out, "zone", ZoneName(player->GetZoneId()));
        Pair(out, "reportDate", DateText(GameTime::GetGameTime().count()));
        Pair(out, "addonTitle", "none (server)");
        Pair(out, "category", "general");
        out += "}";
        return out;
    }

    std::string AddServerPairs(std::string json, Player* player)
    {
        size_t close = json.find_last_of('}');
        std::string inside = json.substr(1, close - 1);
        bool empty = inside.find_first_not_of(" \t\r\n") == std::string::npos;
        json.erase(close);
        json += (empty ? "" : ",") + ServerPairs(player) + "}";
        return json;
    }

    bool LooksLikeJson(std::string const& text)
    {
        size_t first = text.find_first_not_of(" \t\r\n");
        size_t last = text.find_last_not_of(" \t\r\n");
        return first != std::string::npos && text[first] == '{' && text[last] == '}';
    }

    // the client's own block, built here when it is missing (same lines and tabs as the client writes them)
    std::string ServerContent(Player* player)
    {
        std::string out;
        out += "Realm:\t" + realm.Name + "\n";
        out += "Character:\t" + player->GetName() + Acore::StringFormat(" (level {})\n", player->GetLevel());
        MapEntry const* map = sMapStore.LookupEntry(player->GetMapId());
        out += Acore::StringFormat("Map:\t\t{}", player->GetMapId()) + (map ? Acore::StringFormat(" ({})", map->name[sWorld->GetDefaultDbcLocale()]) : std::string()) + "\n";
        out += "Zone:\t\t" + ZoneName(player->GetZoneId()) + "\n";
        out += Acore::StringFormat("Position:\t{:f} {:f} {:f}, {:f}\n", player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetOrientation());
        if (Unit* target = player->GetSelectedUnit())
            out += "Target:\t" + target->GetName() + "\n";
        out += "Auras:\n";
        for (auto const& [spellId, aura] : player->GetOwnedAuras())
            if (SpellInfo const* info = aura->GetSpellInfo())
                out += Acore::StringFormat("\t{}({})\n", info->SpellName[0], spellId);
        return out;
    }

    // seconds to wait, 0 = may send now
    uint32 RateWait(WorldSession* session)
    {
        if (!cfg.rateCount || !cfg.rateSeconds || session->GetSecurity() >= SEC_GAMEMASTER)
            return 0;
        uint32 now = uint32(GameTime::GetGameTime().count());
        std::deque<uint32>& times = sSent[session->GetAccountId()];
        while (!times.empty() && times.front() + cfg.rateSeconds <= now)
            times.pop_front();
        if (times.size() < cfg.rateCount)
            return 0;
        return std::max<uint32>(1, times.front() + cfg.rateSeconds - now);
    }

    // the newest id in bugreport (or ours, while our last insert may still be on its way). Read at startup and when
    // a config reload turns reporting on (the core's own handler may have added rows while it was off)
    void LoadLastId()
    {
        if (QueryResult r = CharacterDatabase.Query("SELECT MAX(`id`) FROM `bugreport`"))
            if (!r->Fetch()[0].IsNull())
                sLastId = std::max(sLastId, r->Fetch()[0].Get<uint32>());
    }

    // no database read here: the id is counted on from the last one we know
    uint32 NextId()
    {
        return ++sLastId;
    }

    void SendState(Player* player)
    {
        TemucraftAddonSend(player, PREFIX, Acore::StringFormat("STATE~{}~{}", On() ? 1 : 0, (On() && cfg.showButton) ? 1 : 0));
    }

    void RelayToDiscord(uint32 id, std::string const& type, Player* player)
    {
        if (!cfg.discord || !sHasEventQueue)
            return;
        std::string kind = JsonField(type, "feedbacktype") == "0" ? "Bug" : "Feedback";
        std::string subject = JsonField(type, "objectname");
        std::string subjectType = JsonField(type, "reportSubjectType");
        std::string text = JsonField(type, "text");
        if (text.size() > 300)
            text = text.substr(0, 300) + "...";
        std::string message = Acore::StringFormat("Report #{} ({}{}) by {} in {}: {}", id, kind,
            subject.empty() ? std::string() : ", " + (subjectType.empty() ? std::string() : subjectType + ": ") + subject,
            player->GetName(), JsonField(type, "zone"), text);
        std::string source = cfg.discordSource;
        CharacterDatabase.EscapeString(message);
        CharacterDatabase.EscapeString(source);
        CharacterDatabase.Execute("INSERT INTO `chat_transmitter_event_queue` (`source`, `message`) VALUES ('{}', '{}')", source, message);
    }

    // true when the module took the packet (the core's handler must not store it again)
    bool HandleBug(WorldSession* session, WorldPacket const& packet)
    {
        Player* player = session->GetPlayer();
        if (!player)
            return false;

        uint32 suggestion = 0, contentLen = 0, typeLen = 0;
        std::string content, type;
        try
        {
            WorldPacket copy(packet);
            copy.rpos(0);
            copy >> suggestion >> contentLen;
            content = copy.ReadCString(false);
            copy >> typeLen;
            type = copy.ReadCString(false);
        }
        catch (ByteBufferException const&)
        {
            TemucraftAddonSend(player, PREFIX, "ERR");
            return true;
        }

        if (uint32 wait = RateWait(session))
        {
            TemucraftAddonSend(player, PREFIX, Acore::StringFormat("RATE~{}", wait));
            return true;
        }

        content = CleanUtf8(content);
        type = CleanUtf8(type);
        // some clients (or versions of FeedbackUI) send the two the other way round
        if (LooksLikeJson(content) && !LooksLikeJson(type))
            std::swap(content, type);
        if (content.size() > MAX_CONTENT)
            content.resize(MAX_CONTENT);
        if (content.find_first_not_of(" \t\r\n") == std::string::npos)
            content = ServerContent(player);
        if (!LooksLikeJson(type))
            type = WrapPlainText(player, suggestion, type.substr(0, 1000));
        else if (type.size() > MAX_TYPE)
        {
            TemucraftAddonSend(player, PREFIX, "ERR");
            return true;
        }
        type = AddServerPairs(type, player);

        std::string category = JsonField(type, "category");
        if (!KnownCategory(category))
            category = suggestion ? "feedback" : "general";

        uint32 id = NextId();
        std::string typeEsc = type, contentEsc = content;
        CharacterDatabase.EscapeString(typeEsc);
        CharacterDatabase.EscapeString(contentEsc);
        // one asynchronous transaction: the world thread doesn't wait for the database, and the report and its status
        // row go in together
        CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
        trans->Append("INSERT INTO `bugreport` (`id`, `type`, `content`) VALUES ({}, '{}', '{}')", id, typeEsc, contentEsc);
        trans->Append("REPLACE INTO `mod_temucraft_issue_status` (`report_id`, `account`, `guid`, `realm`, `category`, `status`) VALUES ({}, {}, {}, {}, '{}', 1)",
            id, session->GetAccountId(), player->GetGUID().GetCounter(), realm.Id.Realm, category);
        CharacterDatabase.CommitTransaction(trans);

        sSent[session->GetAccountId()].push_back(uint32(GameTime::GetGameTime().count()));
        TemucraftAddonSend(player, PREFIX, Acore::StringFormat("ACK~{}", id));
        LOG_INFO("module", "mod-temucraft-issues: report #{} ({}) from {} (account {})", id, category, player->GetName(), session->GetAccountId());
        RelayToDiscord(id, type, player);
        return true;
    }

    void LoadConfig()
    {
        cfg.enable = sConfigMgr->GetOption<bool>("Temucraft.Issues.Enable", false);
        cfg.ptr = sConfigMgr->GetOption<bool>("Temucraft.PTR.Enable", false);
        cfg.showButton = sConfigMgr->GetOption<bool>("Temucraft.Issues.ShowButton", true);
        cfg.rateCount = sConfigMgr->GetOption<uint32>("Temucraft.Issues.RateLimit.Count", 5);
        cfg.rateSeconds = sConfigMgr->GetOption<uint32>("Temucraft.Issues.RateLimit.Seconds", 600);
        cfg.discord = sConfigMgr->GetOption<bool>("Temucraft.Issues.Discord", false);
        cfg.discordSource = sConfigMgr->GetOption<std::string>("Temucraft.Issues.Discord.Source", "issues");
    }

    // .temucraft issues list / show / close: the fields of a report's JSON
    struct Row
    {
        uint32 id = 0;
        std::string type, content;
        int32 state = -1;      // bugreport.State (-1: no such column)
        int32 status = -1;     // ours (-1: no row, a report from before this module)
        std::string category, closedBy, note;
    };

    bool StatusOpen(Row const& r)
    {
        if (r.status >= 0)
            return r.status != 0;
        return r.state != 0;
    }

    Row MakeRow(Field* f)
    {
        Row r;
        r.id = f[0].Get<uint32>();
        r.type = f[1].Get<std::string>();
        r.content = f[2].Get<std::string>();
        r.state = f[3].IsNull() ? -1 : int32(f[3].Get<int8>());
        r.status = f[4].IsNull() ? -1 : int32(f[4].Get<uint8>());
        r.category = f[5].IsNull() ? std::string() : f[5].Get<std::string>();
        r.closedBy = f[6].IsNull() ? std::string() : f[6].Get<std::string>();
        r.note = f[7].IsNull() ? std::string() : f[7].Get<std::string>();
        return r;
    }

    std::string Select(std::string const& where)
    {
        return Acore::StringFormat("SELECT b.`id`, b.`type`, b.`content`, {}, s.`status`, s.`category`, s.`closed_by`, s.`note` "
            "FROM `bugreport` b LEFT JOIN `mod_temucraft_issue_status` s ON s.`report_id` = b.`id` {}",
            sHasStateColumn ? "b.`State`" : "NULL", where);
    }

    std::string Kind(Row const& r)
    {
        std::string t = JsonField(r.type, "feedbacktype");
        return t == "0" ? "Bug" : t == "1" ? "Suggestion" : t == "2" ? "Survey" : "?";
    }

    std::string Short(std::string text, size_t max)
    {
        if (text.size() > max)
            text = text.substr(0, max) + "...";
        return text;
    }

    // the value of "Key:\t..." in the client's block
    std::string ContentLine(std::string const& content, std::string const& key)
    {
        size_t at = content.find(key + ":\t");
        if (at == std::string::npos)
            return "";
        size_t start = content.find_first_not_of('\t', at + key.size() + 1);
        size_t end = content.find('\n', at);
        return start == std::string::npos ? "" : content.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }

    void SendLong(ChatHandler* handler, std::string const& head, std::string const& text)
    {
        constexpr size_t STEP = 200;
        if (text.empty())
            return;
        bool first = true;
        for (std::string const& piece : TemucraftUtf8Pieces(text, STEP))
        {
            handler->PSendSysMessage("{}{}", first ? head : "    ", piece);
            first = false;
        }
    }
}

class TemucraftIssues_Server : public ServerScript
{
public:
    TemucraftIssues_Server() : ServerScript("TemucraftIssues_Server", { SERVERHOOK_CAN_PACKET_RECEIVE }) { }

    // CMSG_BUG is a world-thread opcode (PROCESS_THREADUNSAFE): this runs in World::UpdateSessions, the player is in world
    bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
    {
        if (!session || packet.GetOpcode() != CMSG_BUG || !On())
            return true;
        return !HandleBug(session, packet);
    }
};

class TemucraftIssues_Player : public PlayerScript
{
public:
    TemucraftIssues_Player() : PlayerScript("TemucraftIssues_Player", { PLAYERHOOK_ON_LOGIN, PLAYERHOOK_CAN_PLAYER_USE_PRIVATE_CHAT }) { }

    void OnPlayerLogin(Player* player) override { SendState(player); }

    bool OnPlayerCanUseChat(Player* player, uint32 type, uint32 language, std::string& msg, Player* receiver) override
    {
        std::string body;
        if (!TemucraftAddonParse(player, type, language, msg, receiver, PREFIX, body))
            return true;
        if (body == "HELLO")
            SendState(player);
        return false;
    }
};

class TemucraftIssues_World : public WorldScript
{
public:
    TemucraftIssues_World() : WorldScript("TemucraftIssues_World", { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP }) { }

    void OnAfterConfigLoad(bool reload) override
    {
        LoadConfig();
        // reporting may have been off (the core's handler stores reports then): catch up on the newest id once
        if (reload && On())
            LoadLastId();
    }

    void OnStartup() override
    {
        sHasStateColumn = CharacterDatabase.Query("SHOW COLUMNS FROM `bugreport` LIKE 'State'") != nullptr;
        sHasEventQueue = CharacterDatabase.Query("SHOW TABLES LIKE 'chat_transmitter_event_queue'") != nullptr;
        if (cfg.discord && !sHasEventQueue)
            LOG_WARN("module", "mod-temucraft-issues: Temucraft.Issues.Discord is on but chat_transmitter_event_queue is missing (mod-chat-transmitter's SQL); no Discord posts.");
        LoadLastId();
        LOG_INFO("module", "mod-temucraft-issues: reporting {} ({}), last report #{}", On() ? "on" : "off", cfg.ptr ? "PTR" : "Live", sLastId);
    }
};

class TemucraftIssues_Commands : public CommandScript
{
public:
    TemucraftIssues_Commands() : CommandScript("TemucraftIssues_Commands") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable root =
        {
            { "temucraft issues list",  HandleList,  104201, Console::Yes },
            { "temucraft issues show",  HandleShow,  104202, Console::Yes },
            { "temucraft issues close", HandleClose, 104203, Console::Yes },
            { "temucraft issues open",  HandleOpen,  104204, Console::Yes },
        };
        return root;
    }

    // newest n (default 10) open reports; "all" also lists closed ones
    static bool HandleList(ChatHandler* handler, Optional<uint32> count, Optional<std::string_view> all)
    {
        uint32 n = std::clamp<uint32>(count.value_or(10), 1, 50);
        bool withClosed = all && *all == "all";
        QueryResult r = CharacterDatabase.Query(Select(Acore::StringFormat("ORDER BY b.`id` DESC LIMIT {}", withClosed ? n : n * 5)));
        if (!r)
        {
            handler->SendSysMessage("Issues: no reports yet.");
            return true;
        }
        handler->PSendSysMessage("Issues: the newest {}{} (.temucraft issues show <id>):", withClosed ? "" : "open ", n);
        uint32 shown = 0;
        do
        {
            Row row = MakeRow(r->Fetch());
            if (!withClosed && !StatusOpen(row))
                continue;
            std::string subject = JsonField(row.type, "objectname");
            if (subject.empty())
                subject = JsonField(row.type, "surveyname");
            std::string category = row.category.empty() ? JsonField(row.type, "category") : row.category;
            handler->PSendSysMessage("  #{} [{}] {}{} {} - {} in {}: {}", row.id, StatusOpen(row) ? "open" : "closed", Kind(row),
                category.empty() ? std::string() : "/" + category, subject.empty() ? std::string() : "\"" + subject + "\"",
                JsonField(row.type, "name"), JsonField(row.type, "zone"), Short(JsonField(row.type, "text"), 80));
        } while (++shown < n && r->NextRow());
        return true;
    }

    static bool HandleShow(ChatHandler* handler, uint32 id)
    {
        QueryResult r = CharacterDatabase.Query(Select(Acore::StringFormat("WHERE b.`id` = {}", id)));
        if (!r)
        {
            handler->PSendSysMessage("Issues: no report #{}.", id);
            return true;
        }
        Row row = MakeRow(r->Fetch());
        auto j = [&](char const* key) { return JsonField(row.type, key); };
        handler->PSendSysMessage("Issues: report #{} [{}{}] {} / {}", row.id, StatusOpen(row) ? "open" : "closed",
            row.closedBy.empty() ? std::string() : " by " + row.closedBy, Kind(row), row.category.empty() ? j("category") : row.category);
        if (!j("reportSubjectType").empty() || !j("objectname").empty())
            handler->PSendSysMessage("  Subject: {} {} (id {})", j("reportSubjectType"), j("objectname"), j("reportSubjectId"));
        handler->PSendSysMessage("  From: {} ({}), account {}, realm {} {}", j("name"), j("character"), j("serverAccountId"), j("serverRealmId"), j("serverRealmType"));
        handler->PSendSysMessage("  Where: {} / {} ({}), map {} instance {}, {}", j("zone"), j("map"), j("coords"), j("serverMap"), j("serverInstanceId"), j("serverPosition"));
        if (!ContentLine(row.content, "Target").empty())
            handler->PSendSysMessage("  Target: {} {}", ContentLine(row.content, "Target"), j("serverTargetEntry"));
        handler->PSendSysMessage("  When: {}  client {} build {}  core {}", j("reportDate"), j("temucraftClientVersion"), j("build"), j("serverCoreRevision"));
        SendLong(handler, "  Text: ", j("text"));
        if (!row.note.empty())
            SendLong(handler, "  Note: ", row.note);
        return true;
    }

    static bool SetStatus(ChatHandler* handler, uint32 id, bool open, Tail note)
    {
        if (!CharacterDatabase.Query("SELECT 1 FROM `bugreport` WHERE `id` = {}", id))
        {
            handler->PSendSysMessage("Issues: no report #{}.", id);
            return true;
        }
        std::string by = handler->GetSession() ? handler->GetSession()->GetPlayerName() : "Console";
        std::string text(note);
        CharacterDatabase.EscapeString(by);
        CharacterDatabase.EscapeString(text);
        if (open)
            CharacterDatabase.Execute("INSERT INTO `mod_temucraft_issue_status` (`report_id`, `status`) VALUES ({}, 1) "
                "ON DUPLICATE KEY UPDATE `status` = 1, `closed_by` = NULL, `closed_at` = NULL", id);
        else
            CharacterDatabase.Execute("INSERT INTO `mod_temucraft_issue_status` (`report_id`, `status`, `closed_by`, `closed_at`, `note`) VALUES ({}, 0, '{}', NOW(), NULLIF('{}', '')) "
                "ON DUPLICATE KEY UPDATE `status` = 0, `closed_by` = VALUES(`closed_by`), `closed_at` = NOW(), `note` = COALESCE(VALUES(`note`), `note`)", id, by, text);
        // the dashboard's open / closed tabs read bugreport.State (1 open, 0 closed)
        if (sHasStateColumn)
            CharacterDatabase.Execute("UPDATE `bugreport` SET `State` = {} WHERE `id` = {}", open ? 1 : 0, id);
        handler->PSendSysMessage("Issues: report #{} {}.", id, open ? "opened again" : "closed");
        return true;
    }

    static bool HandleClose(ChatHandler* handler, uint32 id, Tail note) { return SetStatus(handler, id, false, note); }
    static bool HandleOpen(ChatHandler* handler, uint32 id) { return SetStatus(handler, id, true, Tail{}); }
};

void AddTemucraftIssuesScripts()
{
    new TemucraftIssues_Server();
    new TemucraftIssues_Player();
    new TemucraftIssues_World();
    new TemucraftIssues_Commands();
}
