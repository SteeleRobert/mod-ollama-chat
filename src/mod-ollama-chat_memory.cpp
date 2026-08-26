#include "mod-ollama-chat_memory.h"
#include "mod-ollama-chat_config.h"
#include "mod-ollama-chat_api.h"
#include "mod-ollama-chat-utilities.h"
#include "Creature.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "Group.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "PlayerbotAI.h"
#include "PlayerbotMgr.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>
#include <fmt/core.h>
#include <nlohmann/json.hpp>

// --------------------------------------------
// Module state
// --------------------------------------------

namespace
{
    // Buffered events plus the in-memory coalescing index. Guarded by g_MemoryMutex.
    std::mutex                  g_MemoryMutex;
    std::vector<BotMemoryEvent> g_MemoryPending;

    // botGuid -> "<event_type>\x1f<coalesce_key>" -> index into g_MemoryPending
    std::unordered_map<uint64_t, std::unordered_map<std::string, size_t>> g_MemoryCoalesce;

    // Deduplication state for the two hooks that would otherwise fire a firehose.
    std::unordered_map<uint64_t, time_t>                                  g_MemoryDeathCauseNotes;
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, time_t>>    g_MemoryAttackerSeen;

    // Per-bot retrieval cache. Loaded on first chat, kept current by RecordBotEvent.
    struct BotMemoryCacheEntry
    {
        std::deque<BotMemoryEvent> events;      // oldest first
        std::deque<std::string>    chapters;    // oldest first
        bool                       loaded = false;
    };

    std::mutex                                            g_MemoryCacheMutex;
    std::unordered_map<uint64_t, BotMemoryCacheEntry>      g_MemoryCache;

    std::atomic<bool> g_MemoryWorkerBusy{false};
    time_t            g_LastMemoryFlushTime     = 0;
    time_t            g_LastMemorySummarizeTime = 0;

    constexpr char COALESCE_SEPARATOR = '\x1f';

    // Upper bound on how many bots the retrieval cache holds before it is dropped.
    constexpr size_t MEMORY_CACHE_MAX_BOTS = 500;

    // --------------------------------------------
    // Small helpers
    // --------------------------------------------

    std::string SqlText(const std::string& value)
    {
        if (value.empty())
            return "NULL";

        std::string escaped = value;
        CharacterDatabase.EscapeString(escaped);
        return "'" + escaped + "'";
    }

    std::string SqlGuid(uint64_t guid)
    {
        return guid ? std::to_string(guid) : "NULL";
    }

    // The `detail` column is a real JSON column, so anything that is not an object has
    // to go in as NULL rather than being rejected by the server.
    std::string SqlDetail(const std::string& detail)
    {
        if (detail.empty() || detail.front() != '{')
            return "NULL";

        return SqlText(detail);
    }

    std::string GetZoneName(uint32_t zoneId)
    {
        if (!zoneId)
            return "";

        if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(zoneId))
            if (area->area_name[0] && *area->area_name[0])
                return area->area_name[0];

        return "";
    }

    // Safe from any thread: goes to the database rather than to ObjectAccessor.
    std::string GetCharacterNameFromDB(uint64_t rawGuid)
    {
        if (!rawGuid)
            return "";

        QueryResult result = CharacterDatabase.Query(SafeFormat(
            "SELECT name FROM characters WHERE guid = {}", ObjectGuid(rawGuid).GetCounter()));

        return result ? (*result)[0].Get<std::string>() : "";
    }

    std::string FormatRelativeTime(time_t then, time_t now)
    {
        double seconds = difftime(now, then);
        if (seconds < 0.0)
            seconds = 0.0;

        if (seconds < 90.0)
            return "just now";
        if (seconds < 3600.0)
            return SafeFormat("{} minutes ago", static_cast<uint32_t>(seconds / 60.0));
        if (seconds < 86400.0)
        {
            uint32_t hours = static_cast<uint32_t>(seconds / 3600.0);
            return SafeFormat("{} {} ago", hours, hours == 1 ? "hour" : "hours");
        }
        if (seconds < 604800.0)
        {
            uint32_t days = static_cast<uint32_t>(seconds / 86400.0);
            return SafeFormat("{} {} ago", days, days == 1 ? "day" : "days");
        }

        uint32_t weeks = static_cast<uint32_t>(seconds / 604800.0);
        return SafeFormat("{} {} ago", weeks, weeks == 1 ? "week" : "weeks");
    }

    std::string MakeCoalesceLookup(const std::string& eventType, const std::string& coalesceKey)
    {
        return eventType + COALESCE_SEPARATOR + coalesceKey;
    }

    float GetEventRarityWeight(const std::string& eventType)
    {
        auto it = g_MemoryRarityWeights.find(eventType);
        if (it != g_MemoryRarityWeights.end())
            return it->second;

        // Unknown types are not second-class citizens; they just take the default weight.
        return g_MemoryDefaultRarityWeight;
    }

    // Rarity, decayed by age, so one death outranks fifty gnolls without the log
    // ever being able to bury a recent event entirely.
    float ScoreEvent(const BotMemoryEvent& ev, time_t now)
    {
        float weight    = GetEventRarityWeight(ev.eventType);
        double ageHours = std::max(0.0, difftime(now, ev.timestamp)) / 3600.0;
        double halfLife = g_MemoryRecencyHalfLifeHours > 0 ? static_cast<double>(g_MemoryRecencyHalfLifeHours) : 24.0;

        return static_cast<float>(weight / (1.0 + ageHours / halfLife));
    }

    size_t GetMemoryCacheCapacity()
    {
        return std::max<size_t>(static_cast<size_t>(g_MemoryRetrievalEvents) * 5, 40);
    }

    // Renders the `detail` JSON as "key=value, key=value", skipping the keys config
    // marks as noise and anything that merely repeats the actor name.
    std::string DescribeDetail(const std::string& detailJson, const std::string& actorName)
    {
        if (detailJson.empty() || detailJson.front() != '{')
            return "";

        std::string rendered;

        try
        {
            nlohmann::json parsed = nlohmann::json::parse(detailJson);
            if (!parsed.is_object())
                return "";

            for (auto it = parsed.begin(); it != parsed.end(); ++it)
            {
                if (std::find(g_MemoryDetailSkipKeys.begin(), g_MemoryDetailSkipKeys.end(), it.key()) != g_MemoryDetailSkipKeys.end())
                    continue;

                std::string value = it.value().is_string() ? it.value().get<std::string>() : it.value().dump();
                if (value.empty() || value == "null")
                    continue;
                if (!actorName.empty() && value == actorName)
                    continue;

                if (!rendered.empty())
                    rendered += ", ";

                rendered += it.key() + "=" + value;
            }
        }
        catch (const std::exception& e)
        {
            if (g_DebugEnabled)
                LOG_INFO("server.loading", "[Ollama Chat] Memory: could not render detail '{}': {}", detailJson, e.what());

            return "";
        }

        return rendered;
    }

    std::string TrimWhitespace(const std::string& text)
    {
        size_t first = text.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
            return "";

        size_t last = text.find_last_not_of(" \t\r\n");
        return text.substr(first, last - first + 1);
    }

    // Models like to wrap an answer in ```json ... ``` even when told not to.
    std::string StripMarkdownFences(const std::string& text)
    {
        std::string result = TrimWhitespace(text);
        if (result.rfind("```", 0) != 0)
            return result;

        size_t firstLineEnd = result.find('\n');
        if (firstLineEnd == std::string::npos)
            return result;

        result = result.substr(firstLineEnd + 1);

        size_t closing = result.rfind("```");
        if (closing != std::string::npos)
            result = result.substr(0, closing);

        return TrimWhitespace(result);
    }

    // First balanced {...} block, quote- and escape-aware, so prose wrapped around the
    // object does not defeat it.
    std::string ExtractJsonObject(const std::string& text)
    {
        size_t start = text.find('{');
        if (start == std::string::npos)
            return "";

        int  depth    = 0;
        bool inString = false;
        bool escaped  = false;

        for (size_t i = start; i < text.size(); ++i)
        {
            char c = text[i];

            if (escaped)
            {
                escaped = false;
                continue;
            }

            if (c == '\\')
            {
                if (inString)
                    escaped = true;

                continue;
            }

            if (c == '"')
            {
                inString = !inString;
                continue;
            }

            if (inString)
                continue;

            if (c == '{')
            {
                ++depth;
            }
            else if (c == '}' && --depth == 0)
            {
                return text.substr(start, i - start + 1);
            }
        }

        return "";
    }

    // Pulls the chapter out of a summariser reply.
    //
    // The call sets format=json and the prompt states the required shape, but nothing
    // here trusts either: on this stack a schema in `format` is silently ignored and the
    // model can answer with markdown prose. So this degrades - exact shape, then any
    // string field, then the prose itself with fences stripped - and reports whether the
    // reply was actually the shape that was asked for. The raw reply is logged either
    // way, so a bad run is inspectable in SQL without re-running anything.
    std::string ExtractChapterFromResponse(const std::string& response, bool& parsedOk)
    {
        parsedOk = false;

        if (response.empty())
            return "";

        std::string candidate = ExtractJsonObject(response);
        if (!candidate.empty())
        {
            try
            {
                nlohmann::json parsed = nlohmann::json::parse(candidate);
                if (parsed.is_object())
                {
                    if (parsed.contains("chapter") && parsed["chapter"].is_string())
                    {
                        std::string chapter = TrimWhitespace(parsed["chapter"].get<std::string>());
                        if (!chapter.empty())
                        {
                            parsedOk = true;
                            return chapter;
                        }
                    }

                    // Right shape, wrong key name: take the first non-empty string field.
                    for (auto it = parsed.begin(); it != parsed.end(); ++it)
                    {
                        if (!it.value().is_string())
                            continue;

                        std::string salvaged = TrimWhitespace(it.value().get<std::string>());
                        if (!salvaged.empty())
                            return salvaged;
                    }
                }
            }
            catch (const std::exception&)
            {
                // Not parseable - fall through to the prose.
            }
        }

        return StripMarkdownFences(response);
    }

    // --------------------------------------------
    // Retrieval cache
    // --------------------------------------------

    // Caller must hold g_MemoryCacheMutex.
    void LoadBotMemoryCache(uint64_t botGuid, BotMemoryCacheEntry& entry)
    {
        entry.loaded = true;

        QueryResult events = CharacterDatabase.Query(SafeFormat(
            "SELECT id, UNIX_TIMESTAMP(timestamp), event_type, actor_guid, actor_name, map, zone, area, "
            "bot_level, count, coalesce_key, detail FROM mod_ollama_chat_bot_events "
            "WHERE bot_guid = {} ORDER BY timestamp DESC, id DESC LIMIT {}",
            botGuid, GetMemoryCacheCapacity()));

        if (events)
        {
            do
            {
                Field* fields = events->Fetch();

                BotMemoryEvent ev;
                ev.id          = fields[0].Get<uint64_t>();
                ev.botGuid     = botGuid;
                ev.timestamp   = static_cast<time_t>(fields[1].Get<uint64_t>());
                ev.eventType   = fields[2].Get<std::string>();
                ev.actorGuid   = fields[3].IsNull() ? 0 : fields[3].Get<uint64_t>();
                ev.actorName   = fields[4].IsNull() ? "" : fields[4].Get<std::string>();
                ev.mapId       = fields[5].IsNull() ? 0 : fields[5].Get<uint32_t>();
                ev.zoneId      = fields[6].IsNull() ? 0 : fields[6].Get<uint32_t>();
                ev.areaId      = fields[7].IsNull() ? 0 : fields[7].Get<uint32_t>();
                ev.botLevel    = fields[8].Get<uint8_t>();
                ev.count       = fields[9].Get<uint32_t>();
                ev.coalesceKey = fields[10].IsNull() ? "" : fields[10].Get<std::string>();
                ev.detail      = fields[11].IsNull() ? "" : fields[11].Get<std::string>();

                // The query walks backwards in time, the cache is kept oldest first.
                entry.events.push_front(std::move(ev));
            } while (events->NextRow());
        }

        QueryResult chapters = CharacterDatabase.Query(SafeFormat(
            "SELECT chapter FROM mod_ollama_chat_bot_biography WHERE bot_guid = {} "
            "ORDER BY period_end DESC, id DESC LIMIT {}",
            botGuid, std::max<uint32_t>(g_MemoryRetrievalChapters, 1)));

        if (chapters)
        {
            do
            {
                entry.chapters.push_front((*chapters)[0].Get<std::string>());
            } while (chapters->NextRow());
        }
    }

    // Keeps the retrieval cache in step with a freshly recorded event, so a chat that
    // happens seconds later already knows about it. Never touches the database.
    void TouchMemoryCache(const BotMemoryEvent& ev, bool coalesced)
    {
        std::lock_guard<std::mutex> lock(g_MemoryCacheMutex);

        auto it = g_MemoryCache.find(ev.botGuid);
        if (it == g_MemoryCache.end() || !it->second.loaded)
            return;     // nothing cached yet: the first retrieval will read it from the database

        BotMemoryCacheEntry& entry = it->second;

        if (coalesced && !ev.coalesceKey.empty())
        {
            for (auto rit = entry.events.rbegin(); rit != entry.events.rend(); ++rit)
            {
                if (rit->eventType == ev.eventType && rit->coalesceKey == ev.coalesceKey)
                {
                    rit->count     = ev.count;
                    rit->timestamp = ev.timestamp;
                    return;
                }
            }
        }

        entry.events.push_back(ev);
        while (entry.events.size() > GetMemoryCacheCapacity())
            entry.events.pop_front();
    }

    void AppendChapterToCache(uint64_t botGuid, const std::string& chapter)
    {
        std::lock_guard<std::mutex> lock(g_MemoryCacheMutex);

        auto it = g_MemoryCache.find(botGuid);
        if (it == g_MemoryCache.end() || !it->second.loaded)
            return;

        it->second.chapters.push_back(chapter);
        while (it->second.chapters.size() > std::max<uint32_t>(g_MemoryRetrievalChapters, 1))
            it->second.chapters.pop_front();
    }

    // A rewritten biography invalidates whatever chapters were cached.
    void InvalidateChapterCache(uint64_t botGuid)
    {
        std::lock_guard<std::mutex> lock(g_MemoryCacheMutex);

        auto it = g_MemoryCache.find(botGuid);
        if (it != g_MemoryCache.end())
            it->second.loaded = false;
    }
}

// --------------------------------------------
// BotMemoryDetail
// --------------------------------------------

BotMemoryDetail& BotMemoryDetail::AddRaw(const std::string& key, const std::string& encodedValue)
{
    _fields.emplace_back(key, encodedValue);
    return *this;
}

BotMemoryDetail& BotMemoryDetail::Add(const std::string& key, const std::string& value)
{
    if (value.empty())
        return *this;

    return AddRaw(key, nlohmann::json(SanitizeUTF8(value)).dump());
}

BotMemoryDetail& BotMemoryDetail::Add(const std::string& key, const char* value)
{
    return Add(key, std::string(value ? value : ""));
}

std::string BotMemoryDetail::Dump() const
{
    if (_fields.empty())
        return "";

    std::string result = "{";
    bool first = true;

    for (const auto& [key, encodedValue] : _fields)
    {
        if (!first)
            result += ",";

        result += nlohmann::json(key).dump() + ":" + encodedValue;
        first = false;
    }

    return result + "}";
}

// --------------------------------------------
// Capture
// --------------------------------------------

bool IsBotMemoryEventEnabled(const std::string& eventType)
{
    if (!g_Enable || !g_MemoryEnable || eventType.empty())
        return false;

    // Deny-list, never an allow-list: a type nobody has configured is captured.
    return g_MemoryDisabledEventTypes.find(eventType) == g_MemoryDisabledEventTypes.end();
}

void RecordBotEventByGuid(Player* bot, const std::string& eventType, uint64_t actorGuid, const std::string& actorName,
                          const std::string& detailJson, const std::string& coalesceKey)
{
    if (!bot || !IsBotMemoryEventEnabled(eventType))
        return;

    // Bots only. Real players keep their own memories.
    if (!PlayerbotsMgr::instance().GetPlayerbotAI(bot))
        return;

    BotMemoryEvent ev;
    ev.botGuid     = bot->GetGUID().GetRawValue();
    ev.timestamp   = time(nullptr);
    ev.eventType   = eventType;
    ev.actorGuid   = actorGuid;
    ev.actorName   = SanitizeUTF8(actorName);
    ev.mapId       = bot->GetMapId();
    ev.zoneId      = bot->GetZoneId();
    ev.areaId      = bot->GetAreaId();
    ev.x           = bot->GetPositionX();
    ev.y           = bot->GetPositionY();
    ev.z           = bot->GetPositionZ();
    ev.botLevel    = static_cast<uint8_t>(bot->GetLevel());
    ev.count       = 1;
    ev.coalesceKey = coalesceKey;
    ev.detail      = detailJson;

    bool coalesced = false;

    {
        std::lock_guard<std::mutex> lock(g_MemoryMutex);

        if (!ev.coalesceKey.empty() && g_MemoryCoalesceWindowSec > 0)
        {
            auto& byKey  = g_MemoryCoalesce[ev.botGuid];
            std::string lookup = MakeCoalesceLookup(ev.eventType, ev.coalesceKey);
            auto  slot   = byKey.find(lookup);

            if (slot != byKey.end() && slot->second < g_MemoryPending.size())
            {
                BotMemoryEvent& open = g_MemoryPending[slot->second];
                if (difftime(ev.timestamp, open.timestamp) <= static_cast<double>(g_MemoryCoalesceWindowSec))
                {
                    // A repeat of something still open: bump the counter, do not add a row.
                    ++open.count;
                    open.timestamp = ev.timestamp;
                    open.botLevel  = ev.botLevel;
                    ev             = open;
                    coalesced      = true;
                }
            }

            if (!coalesced)
            {
                byKey[lookup] = g_MemoryPending.size();
                g_MemoryPending.push_back(ev);
            }
        }
        else
        {
            g_MemoryPending.push_back(ev);
        }
    }

    TouchMemoryCache(ev, coalesced);

    if (g_DebugEnabled)
    {
        LOG_INFO("server.loading", "[Ollama Chat] Memory: {} '{}'{}{}",
                 bot->GetName(), eventType,
                 ev.actorName.empty() ? "" : " actor=" + ev.actorName,
                 coalesced ? SafeFormat(" (coalesced, x{})", ev.count) : "");
    }
}

void RecordBotEvent(Player* bot, const std::string& eventType, Player* actor,
                    const std::string& detailJson, const std::string& coalesceKey)
{
    RecordBotEventByGuid(bot, eventType,
                         actor ? actor->GetGUID().GetRawValue() : MEMORY_NO_ACTOR,
                         actor ? actor->GetName() : "",
                         detailJson, coalesceKey);
}

void NoteBotDeathCauseRecorded(Player* bot)
{
    if (!bot || !PlayerbotsMgr::instance().GetPlayerbotAI(bot))
        return;

    std::lock_guard<std::mutex> lock(g_MemoryMutex);
    g_MemoryDeathCauseNotes[bot->GetGUID().GetRawValue()] = time(nullptr);
}

bool ConsumeBotDeathCauseNote(Player* bot)
{
    if (!bot)
        return false;

    std::lock_guard<std::mutex> lock(g_MemoryMutex);

    auto it = g_MemoryDeathCauseNotes.find(bot->GetGUID().GetRawValue());
    if (it == g_MemoryDeathCauseNotes.end())
        return false;

    bool fresh = difftime(time(nullptr), it->second) <= static_cast<double>(g_MemoryDeathCauseGraceSec);
    g_MemoryDeathCauseNotes.erase(it);

    return fresh;
}

bool ShouldRecordBotAttacker(uint64_t botGuid, uint64_t attackerGuid)
{
    if (!attackerGuid)
        return false;

    time_t now = time(nullptr);

    std::lock_guard<std::mutex> lock(g_MemoryMutex);
    auto& byAttacker = g_MemoryAttackerSeen[botGuid];

    auto it = byAttacker.find(attackerGuid);
    if (it != byAttacker.end() && difftime(now, it->second) < static_cast<double>(g_MemoryAttackerDedupeSec))
        return false;

    byAttacker[attackerGuid] = now;
    return true;
}

// --------------------------------------------
// Rendering
// --------------------------------------------

std::string DescribeBotMemoryEvent(const BotMemoryEvent& ev)
{
    // Deliberately type-agnostic: an event type nobody wrote code for still reads as
    // "<what happened> <to whom> (<its data>) x<how often> in <where>".
    std::string description = ev.eventType;
    std::replace(description.begin(), description.end(), '_', ' ');

    if (!ev.actorName.empty())
        description += " " + ev.actorName;

    std::string detail = DescribeDetail(ev.detail, ev.actorName);
    if (!detail.empty())
        description += " (" + detail + ")";

    if (ev.count > 1)
        description += SafeFormat(" x{}", ev.count);

    std::string zoneName = GetZoneName(ev.zoneId);
    if (!zoneName.empty())
        description += " in " + zoneName;

    return description;
}

// --------------------------------------------
// Persistence
// --------------------------------------------

void FlushBotMemoryToDB()
{
    std::vector<BotMemoryEvent> batch;

    {
        std::lock_guard<std::mutex> lock(g_MemoryMutex);

        // The coalescing index holds indices into the buffer we are about to hand off,
        // so it has to go with it. Cross-flush coalescing is picked up below by matching
        // against the still-open row in the database.
        g_MemoryCoalesce.clear();

        time_t now = time(nullptr);
        for (auto it = g_MemoryAttackerSeen.begin(); it != g_MemoryAttackerSeen.end(); )
        {
            for (auto attacker = it->second.begin(); attacker != it->second.end(); )
            {
                if (difftime(now, attacker->second) >= static_cast<double>(g_MemoryAttackerDedupeSec))
                    attacker = it->second.erase(attacker);
                else
                    ++attacker;
            }

            it = it->second.empty() ? g_MemoryAttackerSeen.erase(it) : std::next(it);
        }

        if (g_MemoryPending.empty())
            return;

        batch.swap(g_MemoryPending);
    }

    uint32_t inserted  = 0;
    uint32_t coalesced = 0;

    for (const BotMemoryEvent& ev : batch)
    {
        if (!ev.coalesceKey.empty() && g_MemoryCoalesceWindowSec > 0)
        {
            QueryResult open = CharacterDatabase.Query(SafeFormat(
                "SELECT id FROM mod_ollama_chat_bot_events WHERE bot_guid = {} AND event_type = {} "
                "AND coalesce_key = {} AND summarized = 0 AND timestamp >= FROM_UNIXTIME({}) "
                "ORDER BY timestamp DESC, id DESC LIMIT 1",
                ev.botGuid, SqlText(ev.eventType), SqlText(ev.coalesceKey),
                static_cast<uint64_t>(std::max<time_t>(0, ev.timestamp - static_cast<time_t>(g_MemoryCoalesceWindowSec)))));

            if (open)
            {
                CharacterDatabase.Execute(SafeFormat(
                    "UPDATE mod_ollama_chat_bot_events SET count = count + {}, timestamp = FROM_UNIXTIME({}), "
                    "bot_level = {} WHERE id = {}",
                    ev.count, static_cast<uint64_t>(ev.timestamp), ev.botLevel, (*open)[0].Get<uint64_t>()));

                ++coalesced;
                continue;
            }
        }

        CharacterDatabase.Execute(SafeFormat(
            "INSERT INTO mod_ollama_chat_bot_events "
            "(bot_guid, timestamp, event_type, actor_guid, actor_name, map, zone, area, x, y, z, "
            "bot_level, count, coalesce_key, detail) VALUES "
            "({}, FROM_UNIXTIME({}), {}, {}, {}, {}, {}, {}, {:.3f}, {:.3f}, {:.3f}, {}, {}, {}, {})",
            ev.botGuid, static_cast<uint64_t>(ev.timestamp), SqlText(ev.eventType),
            SqlGuid(ev.actorGuid), SqlText(ev.actorName),
            ev.mapId, ev.zoneId, ev.areaId, ev.x, ev.y, ev.z,
            ev.botLevel, ev.count, SqlText(ev.coalesceKey), SqlDetail(ev.detail)));

        ++inserted;
    }

    if (g_DebugEnabled)
    {
        LOG_INFO("server.loading", "[Ollama Chat] Memory: flushed {} new events, folded {} into open rows.",
                 inserted, coalesced);
    }
}

// --------------------------------------------
// Summarization
// --------------------------------------------

namespace
{
    // Plain JSON mode, not a schema.
    //
    // MEASURED on this stack (MLX build of nemotron, tested direct on :11436 and through
    // the shim): a JSON schema in `format` is silently ignored and the reply comes back
    // as markdown prose, whereas "json" genuinely constrains the model. The required
    // shape therefore lives in the prompt text, and ExtractChapterFromResponse assumes
    // nothing about the reply.
    const char* CHAPTER_FORMAT = "json";

    // Records one summariser call - prompt, raw reply, what was parsed out of it, whether
    // that parse was the shape asked for, which model, how long it took. Written whether
    // the call succeeded or failed, because a silent garbage-in-garbage-out run is exactly
    // the thing that needs to be visible in SQL afterwards.
    void LogBotMemoryLlmCall(uint64_t botGuid, const char* kind, const std::string& prompt,
                             const std::string& rawReply, const std::string& parsedText,
                             bool parsedOk, uint32_t latencyMs, uint64_t itemsConsumed)
    {
        if (!g_MemoryLlmLogEnable)
            return;

        CharacterDatabase.Execute(SafeFormat(
            "INSERT INTO mod_ollama_chat_bot_memory_llm_log "
            "(bot_guid, kind, model, latency_ms, items_consumed, parsed_ok, prompt, raw_reply, parsed_text) "
            "VALUES ({}, {}, {}, {}, {}, {}, {}, {}, {})",
            botGuid, SqlText(kind), SqlText(g_OllamaModel), latencyMs, itemsConsumed,
            parsedOk ? 1 : 0, SqlText(SanitizeUTF8(prompt)), SqlText(SanitizeUTF8(rawReply)),
            SqlText(SanitizeUTF8(parsedText))));
    }

    // Keeps the newest N rows. The log is a debugging aid, not a permanent record.
    void TrimBotMemoryLlmLog()
    {
        if (!g_MemoryLlmLogEnable || g_MemoryLlmLogKeepRows == 0)
            return;

        QueryResult cutoff = CharacterDatabase.Query(SafeFormat(
            "SELECT id FROM mod_ollama_chat_bot_memory_llm_log ORDER BY id DESC LIMIT 1 OFFSET {}",
            g_MemoryLlmLogKeepRows));

        if (!cutoff)
            return;

        CharacterDatabase.Execute(SafeFormat(
            "DELETE FROM mod_ollama_chat_bot_memory_llm_log WHERE id <= {}", (*cutoff)[0].Get<uint64_t>()));
    }

    struct SummarizableBot
    {
        uint64_t botGuid = 0;
        uint32_t pending = 0;
    };

    std::vector<SummarizableBot> FindBotsNeedingSummary()
    {
        std::vector<SummarizableBot> bots;

        time_t cutoff = time(nullptr) - static_cast<time_t>(g_MemorySummarizeMaxAgeHours) * 3600;

        QueryResult result = CharacterDatabase.Query(SafeFormat(
            "SELECT bot_guid, COUNT(*) AS pending FROM mod_ollama_chat_bot_events WHERE summarized = 0 "
            "GROUP BY bot_guid HAVING pending >= {} OR MIN(timestamp) <= FROM_UNIXTIME({}) "
            "ORDER BY pending DESC LIMIT {}",
            g_MemorySummarizeThreshold, static_cast<uint64_t>(std::max<time_t>(0, cutoff)),
            std::max<uint32_t>(g_MemorySummarizeBotsPerPass, 1)));

        if (!result)
            return bots;

        do
        {
            SummarizableBot bot;
            bot.botGuid = (*result)[0].Get<uint64_t>();
            bot.pending = (*result)[1].Get<uint64_t>();
            bots.push_back(bot);
        } while (result->NextRow());

        return bots;
    }

    void SummarizeOneBot(uint64_t botGuid)
    {
        QueryResult result = CharacterDatabase.Query(SafeFormat(
            "SELECT id, UNIX_TIMESTAMP(timestamp), event_type, actor_name, zone, bot_level, count, detail "
            "FROM mod_ollama_chat_bot_events WHERE bot_guid = {} AND summarized = 0 "
            "ORDER BY timestamp ASC, id ASC LIMIT {}",
            botGuid, std::max<uint32_t>(g_MemorySummarizeMaxEvents, 1)));

        if (!result)
            return;

        std::vector<uint64_t> consumedIds;
        std::string           renderedEvents;
        time_t                periodStart = 0;
        time_t                periodEnd   = 0;
        uint8_t               levelStart  = 0;
        uint8_t               levelEnd    = 0;

        do
        {
            Field* fields = result->Fetch();

            BotMemoryEvent ev;
            ev.id        = fields[0].Get<uint64_t>();
            ev.botGuid   = botGuid;
            ev.timestamp = static_cast<time_t>(fields[1].Get<uint64_t>());
            ev.eventType = fields[2].Get<std::string>();
            ev.actorName = fields[3].IsNull() ? "" : fields[3].Get<std::string>();
            ev.zoneId    = fields[4].IsNull() ? 0 : fields[4].Get<uint32_t>();
            ev.botLevel  = fields[5].Get<uint8_t>();
            ev.count     = fields[6].Get<uint32_t>();
            ev.detail    = fields[7].IsNull() ? "" : fields[7].Get<std::string>();

            if (consumedIds.empty())
            {
                periodStart = ev.timestamp;
                levelStart  = ev.botLevel;
            }

            periodEnd = ev.timestamp;
            levelEnd  = ev.botLevel;

            consumedIds.push_back(ev.id);
            renderedEvents += SafeFormat("- at level {}: {}\n", ev.botLevel, DescribeBotMemoryEvent(ev));
        } while (result->NextRow());

        if (consumedIds.empty())
            return;

        std::string botName = GetCharacterNameFromDB(botGuid);
        if (botName.empty())
            botName = "the adventurer";

        std::string prompt = SafeFormat(
            g_MemorySummarizePromptTemplate,
            fmt::arg("bot_name", botName),
            fmt::arg("level_start", levelStart),
            fmt::arg("level_end", levelEnd),
            fmt::arg("event_count", consumedIds.size()),
            fmt::arg("events", renderedEvents));

        auto        startedAt = std::chrono::steady_clock::now();
        std::string rawReply  = QueryOllamaAPIStructured(prompt, CHAPTER_FORMAT);
        uint32_t    latencyMs = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - startedAt).count());

        bool        parsedOk = false;
        std::string chapter  = ExtractChapterFromResponse(rawReply, parsedOk);

        LogBotMemoryLlmCall(botGuid, "summarize", prompt, rawReply, chapter, parsedOk, latencyMs, consumedIds.size());

        if (chapter.empty())
        {
            LOG_ERROR("server.loading", "[Ollama Chat] Memory: summarisation produced no chapter for bot {}; "
                                        "leaving its {} events unsummarised for the next pass. "
                                        "The prompt and raw reply are in mod_ollama_chat_bot_memory_llm_log.",
                      botGuid, consumedIds.size());
            return;
        }

        if (!parsedOk)
        {
            LOG_ERROR("server.loading", "[Ollama Chat] Memory: summariser for bot {} did not answer with "
                                        "{{\"chapter\": ...}}; salvaged the prose instead. Raw reply is in "
                                        "mod_ollama_chat_bot_memory_llm_log.", botGuid);
        }

        CharacterDatabase.Execute(SafeFormat(
            "INSERT INTO mod_ollama_chat_bot_biography "
            "(bot_guid, period_start, period_end, level_start, level_end, chapter, events_consumed) "
            "VALUES ({}, FROM_UNIXTIME({}), FROM_UNIXTIME({}), {}, {}, {}, {})",
            botGuid, static_cast<uint64_t>(periodStart), static_cast<uint64_t>(periodEnd),
            levelStart, levelEnd, SqlText(SanitizeUTF8(chapter)), consumedIds.size()));

        std::string ids;
        for (uint64_t id : consumedIds)
        {
            if (!ids.empty())
                ids += ",";

            ids += std::to_string(id);
        }

        // Raw events are never deleted - the log is the character's continuous history,
        // biography chapters are only a layer on top of it.
        CharacterDatabase.Execute(SafeFormat(
            "UPDATE mod_ollama_chat_bot_events SET summarized = 1 WHERE id IN ({})", ids));

        AppendChapterToCache(botGuid, chapter);

        LOG_INFO("server.loading", "[Ollama Chat] Memory: wrote a biography chapter for {} from {} events.",
                 botName, consumedIds.size());
    }

    // Memory should decay, not get truncated: once a bot has too many chapters the
    // oldest half is folded into one "early life" chapter.
    void CompactChaptersForBot(uint64_t botGuid)
    {
        if (g_MemoryMaxChapters == 0)
            return;

        QueryResult count = CharacterDatabase.Query(SafeFormat(
            "SELECT COUNT(*) FROM mod_ollama_chat_bot_biography WHERE bot_guid = {}", botGuid));

        if (!count || (*count)[0].Get<uint64_t>() <= g_MemoryMaxChapters)
            return;

        uint32_t toCompact = std::max<uint32_t>(g_MemoryMaxChapters / 2, 2);

        QueryResult oldest = CharacterDatabase.Query(SafeFormat(
            "SELECT id, UNIX_TIMESTAMP(period_start), UNIX_TIMESTAMP(period_end), level_start, level_end, "
            "chapter, events_consumed FROM mod_ollama_chat_bot_biography WHERE bot_guid = {} "
            "ORDER BY period_end ASC, id ASC LIMIT {}",
            botGuid, toCompact));

        if (!oldest)
            return;

        std::vector<uint64_t> ids;
        std::string           renderedChapters;
        time_t                periodStart    = 0;
        time_t                periodEnd      = 0;
        uint8_t               levelStart     = 0;
        uint8_t               levelEnd       = 0;
        uint64_t              eventsConsumed = 0;

        do
        {
            Field* fields = oldest->Fetch();

            if (ids.empty())
            {
                periodStart = static_cast<time_t>(fields[1].Get<uint64_t>());
                levelStart  = fields[3].Get<uint8_t>();
            }

            periodEnd = static_cast<time_t>(fields[2].Get<uint64_t>());
            levelEnd  = fields[4].Get<uint8_t>();
            eventsConsumed += fields[6].Get<uint32_t>();

            ids.push_back(fields[0].Get<uint64_t>());
            renderedChapters += "- " + fields[5].Get<std::string>() + "\n";
        } while (oldest->NextRow());

        if (ids.size() < 2)
            return;

        std::string botName = GetCharacterNameFromDB(botGuid);
        if (botName.empty())
            botName = "the adventurer";

        std::string prompt = SafeFormat(
            g_MemoryCompactPromptTemplate,
            fmt::arg("bot_name", botName),
            fmt::arg("level_start", levelStart),
            fmt::arg("level_end", levelEnd),
            fmt::arg("chapters", renderedChapters));

        auto        startedAt = std::chrono::steady_clock::now();
        std::string rawReply  = QueryOllamaAPIStructured(prompt, CHAPTER_FORMAT);
        uint32_t    latencyMs = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - startedAt).count());

        bool        parsedOk  = false;
        std::string compacted = ExtractChapterFromResponse(rawReply, parsedOk);

        LogBotMemoryLlmCall(botGuid, "compact", prompt, rawReply, compacted, parsedOk, latencyMs, ids.size());

        if (compacted.empty())
        {
            LOG_ERROR("server.loading", "[Ollama Chat] Memory: chapter compaction failed for bot {}; "
                                        "keeping the existing chapters. The prompt and raw reply are in "
                                        "mod_ollama_chat_bot_memory_llm_log.", botGuid);
            return;
        }

        std::string idList;
        for (uint64_t id : ids)
        {
            if (!idList.empty())
                idList += ",";

            idList += std::to_string(id);
        }

        CharacterDatabase.Execute(SafeFormat(
            "DELETE FROM mod_ollama_chat_bot_biography WHERE id IN ({})", idList));

        CharacterDatabase.Execute(SafeFormat(
            "INSERT INTO mod_ollama_chat_bot_biography "
            "(bot_guid, period_start, period_end, level_start, level_end, chapter, events_consumed) "
            "VALUES ({}, FROM_UNIXTIME({}), FROM_UNIXTIME({}), {}, {}, {}, {})",
            botGuid, static_cast<uint64_t>(periodStart), static_cast<uint64_t>(periodEnd),
            levelStart, levelEnd, SqlText(SanitizeUTF8(compacted)), eventsConsumed));

        InvalidateChapterCache(botGuid);

        LOG_INFO("server.loading", "[Ollama Chat] Memory: compacted {} early chapters of {} into one.",
                 ids.size(), botName);
    }
}

void RunBotMemorySummarizationPass()
{
    if (!g_MemoryEnable || !g_MemoryEnableSummarization)
        return;

    for (const SummarizableBot& bot : FindBotsNeedingSummary())
    {
        SummarizeOneBot(bot.botGuid);
        CompactChaptersForBot(bot.botGuid);
    }

    TrimBotMemoryLlmLog();
}

// --------------------------------------------
// Retrieval
// --------------------------------------------

namespace
{
    // Snapshots the cached memory of a bot, loading it from the database on first use.
    void ReadBotMemoryCache(uint64_t botGuid, std::vector<BotMemoryEvent>& events, std::vector<std::string>& chapters)
    {
        std::lock_guard<std::mutex> lock(g_MemoryCacheMutex);

        // Bots come and go over a long uptime; the cache is a convenience, so dropping
        // all of it and letting it reload lazily is cheaper than tracking who logged out.
        if (g_MemoryCache.size() > MEMORY_CACHE_MAX_BOTS && g_MemoryCache.find(botGuid) == g_MemoryCache.end())
            g_MemoryCache.clear();

        BotMemoryCacheEntry& entry = g_MemoryCache[botGuid];
        if (!entry.loaded)
        {
            entry.events.clear();
            entry.chapters.clear();
            LoadBotMemoryCache(botGuid, entry);
        }

        events.assign(entry.events.begin(), entry.events.end());
        chapters.assign(entry.chapters.begin(), entry.chapters.end());
    }
}

std::string GetBotMemoryPrompt(Player* bot)
{
    if (!bot || !g_Enable || !g_MemoryEnable)
        return "";

    uint64_t botGuid = bot->GetGUID().GetRawValue();
    time_t   now     = time(nullptr);

    std::vector<BotMemoryEvent> events;
    std::vector<std::string>    chapters;
    ReadBotMemoryCache(botGuid, events, chapters);

    // A bot with no history at all gets no memory block, rather than an identity line
    // introducing nothing.
    if (events.empty() && chapters.empty())
        return "";

    std::string result;

    // 1. Identity anchor.
    if (!g_MemoryIdentityTemplate.empty())
    {
        result += SafeFormat(
            g_MemoryIdentityTemplate,
            fmt::arg("bot_name", bot->GetName()),
            fmt::arg("bot_level", bot->GetLevel()),
            fmt::arg("bot_zone", GetZoneName(bot->GetZoneId())));
    }

    // 2. The most recent biography chapters.
    if (!chapters.empty() && g_MemoryRetrievalChapters > 0)
    {
        if (chapters.size() > g_MemoryRetrievalChapters)
            chapters.erase(chapters.begin(), chapters.end() - g_MemoryRetrievalChapters);

        result += g_MemoryChapterHeaderTemplate;

        for (const std::string& chapter : chapters)
            result += SafeFormat(g_MemoryChapterLineTemplate, fmt::arg("chapter", chapter));
    }

    // 3. Rarity-weighted recent events, so one death outranks fifty gnolls.
    if (!events.empty() && g_MemoryRetrievalEvents > 0)
    {
        std::vector<const BotMemoryEvent*> ranked;
        ranked.reserve(events.size());

        for (const BotMemoryEvent& ev : events)
            ranked.push_back(&ev);

        std::stable_sort(ranked.begin(), ranked.end(),
                         [now](const BotMemoryEvent* lhs, const BotMemoryEvent* rhs)
                         {
                             return ScoreEvent(*lhs, now) > ScoreEvent(*rhs, now);
                         });

        if (ranked.size() > g_MemoryRetrievalEvents)
            ranked.resize(g_MemoryRetrievalEvents);

        // Selected on interest, presented in the order they happened.
        std::sort(ranked.begin(), ranked.end(),
                  [](const BotMemoryEvent* lhs, const BotMemoryEvent* rhs)
                  {
                      return lhs->timestamp < rhs->timestamp;
                  });

        result += g_MemoryEventHeaderTemplate;

        for (const BotMemoryEvent* ev : ranked)
        {
            result += SafeFormat(
                g_MemoryEventLineTemplate,
                fmt::arg("when", FormatRelativeTime(ev->timestamp, now)),
                fmt::arg("description", DescribeBotMemoryEvent(*ev)),
                fmt::arg("event_type", ev->eventType),
                fmt::arg("actor_name", ev->actorName),
                fmt::arg("count", ev->count),
                fmt::arg("bot_level", ev->botLevel),
                fmt::arg("zone", GetZoneName(ev->zoneId)));
        }
    }

    return result;
}

std::string GetBotSpeakerMemoryLine(Player* bot, uint64_t speakerGuid)
{
    if (!bot || !speakerGuid || !g_Enable || !g_MemoryEnable || g_MemorySpeakerHistoryTemplate.empty())
        return "";

    time_t now = time(nullptr);

    std::vector<BotMemoryEvent> events;
    std::vector<std::string>    chapters;
    ReadBotMemoryCache(bot->GetGUID().GetRawValue(), events, chapters);

    // What this bot remembers *doing* with the person it is talking to: recognition of
    // actions across a restart, not just of chat.
    std::vector<const BotMemoryEvent*> shared;
    for (const BotMemoryEvent& ev : events)
        if (ev.actorGuid == speakerGuid)
            shared.push_back(&ev);

    if (shared.empty())
        return "";

    std::stable_sort(shared.begin(), shared.end(),
                     [now](const BotMemoryEvent* lhs, const BotMemoryEvent* rhs)
                     {
                         return ScoreEvent(*lhs, now) > ScoreEvent(*rhs, now);
                     });

    if (shared.size() > g_MemorySpeakerHistoryEvents)
        shared.resize(g_MemorySpeakerHistoryEvents);

    std::string summary;
    for (const BotMemoryEvent* ev : shared)
    {
        if (!summary.empty())
            summary += "; ";

        summary += SafeFormat("{} ({})", DescribeBotMemoryEvent(*ev), FormatRelativeTime(ev->timestamp, now));
    }

    std::string speakerName = shared.front()->actorName;
    if (speakerName.empty())
    {
        if (Player* speaker = ObjectAccessor::FindPlayer(ObjectGuid(speakerGuid)))
            speakerName = speaker->GetName();
    }

    return SafeFormat(
        g_MemorySpeakerHistoryTemplate,
        fmt::arg("player_name", speakerName),
        fmt::arg("summary", summary));
}

// --------------------------------------------
// Lifecycle
// --------------------------------------------

void InitializeBotMemory()
{
    if (!g_MemoryEnable)
    {
        LOG_INFO("server.loading", "[Ollama Chat] Bot memory is disabled");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_MemoryMutex);
        g_MemoryPending.clear();
        g_MemoryCoalesce.clear();
        g_MemoryDeathCauseNotes.clear();
        g_MemoryAttackerSeen.clear();
    }

    {
        std::lock_guard<std::mutex> lock(g_MemoryCacheMutex);
        g_MemoryCache.clear();
    }

    g_LastMemoryFlushTime     = time(nullptr);
    g_LastMemorySummarizeTime = time(nullptr);

    QueryResult events = CharacterDatabase.Query("SELECT COUNT(*) FROM mod_ollama_chat_bot_events");
    QueryResult chapters = CharacterDatabase.Query("SELECT COUNT(*) FROM mod_ollama_chat_bot_biography");

    LOG_INFO("server.loading", "[Ollama Chat] Bot memory initialized: {} recorded events, {} biography chapters.",
             events ? (*events)[0].Get<uint64_t>() : 0,
             chapters ? (*chapters)[0].Get<uint64_t>() : 0);
}

void BotMemoryUpdate()
{
    if (!g_Enable || !g_MemoryEnable)
        return;

    time_t now = time(nullptr);

    bool flushDue = g_MemoryFlushIntervalSec > 0 &&
                    difftime(now, g_LastMemoryFlushTime) >= static_cast<double>(g_MemoryFlushIntervalSec);
    bool summarizeDue = g_MemoryEnableSummarization && g_MemorySummarizeIntervalSec > 0 &&
                        difftime(now, g_LastMemorySummarizeTime) >= static_cast<double>(g_MemorySummarizeIntervalSec);

    if (!flushDue && !summarizeDue)
        return;

    // One worker at a time: summarisation talks to the LLM and can take a while.
    bool expected = false;
    if (!g_MemoryWorkerBusy.compare_exchange_strong(expected, true))
        return;

    if (flushDue)
        g_LastMemoryFlushTime = now;

    if (summarizeDue)
        g_LastMemorySummarizeTime = now;

    std::thread([summarizeDue]()
    {
        try
        {
            // Always flush first: summarisation reads what capture has written.
            FlushBotMemoryToDB();

            if (summarizeDue)
                RunBotMemorySummarizationPass();
        }
        catch (const std::exception& e)
        {
            LOG_ERROR("server.loading", "[Ollama Chat] Memory worker failed: {}", e.what());
        }

        g_MemoryWorkerBusy.store(false);
    }).detach();
}

void ShutdownBotMemory()
{
    if (!g_MemoryEnable)
        return;

    FlushBotMemoryToDB();

    LOG_INFO("server.loading", "[Ollama Chat] Bot memory flushed on shutdown");
}

// --------------------------------------------
// Module-local hooks that exist only to feed memory
// --------------------------------------------

MemoryOnCombat::MemoryOnCombat() : PlayerScript("MemoryOnCombat", { PLAYERHOOK_ON_PLAYER_ENTER_COMBAT }) {}

void MemoryOnCombat::OnPlayerEnterCombat(Player* player, Unit* enemy)
{
    if (!player || !enemy || !g_MemoryEnable)
        return;

    // Only players; creature aggro is already covered by the kill and death events and
    // would otherwise be a firehose.
    Player* attacker = enemy->ToPlayer();
    if (!attacker || attacker == player)
        return;

    if (!ShouldRecordBotAttacker(player->GetGUID().GetRawValue(), attacker->GetGUID().GetRawValue()))
        return;

    BotMemoryDetail detail;
    detail.Add("attacker_level", attacker->GetLevel());
    detail.Add("attacker_class", static_cast<uint32_t>(attacker->getClass()));
    detail.Add("attacker_faction", attacker->GetTeamId() == TEAM_ALLIANCE ? "Alliance" : "Horde");

    RecordBotEvent(player, MEMORY_EVENT_ATTACKED_BY, attacker, detail.Dump(),
                   SafeFormat("{}:{}", attacker->GetGUID().GetRawValue(), player->GetZoneId()));
}

MemoryOnKilledByCreature::MemoryOnKilledByCreature()
    : PlayerScript("MemoryOnKilledByCreature", { PLAYERHOOK_ON_PLAYER_KILLED_BY_CREATURE }) {}

void MemoryOnKilledByCreature::OnPlayerKilledByCreature(Creature* killer, Player* killed)
{
    if (!killer || !killed || !g_MemoryEnable)
        return;

    BotMemoryDetail detail;
    detail.Add("cause", "creature");
    detail.Add("creature_entry", killer->GetEntry());
    detail.Add("creature_name", killer->GetName());
    detail.Add("creature_level", killer->GetLevel());

    // Never coalesced: every death is its own moment, and the coordinates differ.
    RecordBotEventByGuid(killed, MEMORY_EVENT_DIED, killer->GetGUID().GetRawValue(), killer->GetName(), detail.Dump());

    // Tells the OnPlayerJustDied fallback that this death already has a cause.
    NoteBotDeathCauseRecorded(killed);
}

MemoryOnGroup::MemoryOnGroup() : GroupScript("MemoryOnGroup", { GROUPHOOK_ON_ADD_MEMBER }) {}

void MemoryOnGroup::OnAddMember(Group* group, ObjectGuid guid)
{
    if (!group || !g_MemoryEnable)
        return;

    Player* joiner = ObjectAccessor::FindPlayer(guid);
    if (!joiner)
        return;

    Player* leader = ObjectAccessor::FindPlayer(group->GetLeaderGUID());

    BotMemoryDetail joinerDetail;
    joinerDetail.Add("role", "joined");
    joinerDetail.Add("group_size", static_cast<uint32_t>(group->GetMembersCount()));

    // The bot that just joined remembers who it joined.
    if (leader && leader != joiner)
    {
        RecordBotEvent(joiner, MEMORY_EVENT_GROUPED_WITH, leader, joinerDetail.Dump(),
                       std::to_string(leader->GetGUID().GetRawValue()));
    }

    // ...and every bot already in the group remembers who turned up. Both directions,
    // so "you helped me kill Hogger yesterday" works from either side of the group.
    for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
    {
        Player* member = ref->GetSource();
        if (!member || member == joiner)
            continue;

        BotMemoryDetail memberDetail;
        memberDetail.Add("role", "welcomed");
        memberDetail.Add("group_size", static_cast<uint32_t>(group->GetMembersCount()));

        RecordBotEvent(member, MEMORY_EVENT_GROUPED_WITH, joiner, memberDetail.Dump(),
                       std::to_string(joiner->GetGUID().GetRawValue()));
    }
}
