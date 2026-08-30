#ifndef MOD_OLLAMA_CHAT_MEMORY_H
#define MOD_OLLAMA_CHAT_MEMORY_H

#include "ScriptMgr.h"
#include "Player.h"
#include <cstdint>
#include <ctime>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

// --------------------------------------------
// Episodic Bot Memory
//
// A continuous log of the events that matter to a character, with LLM-written biography
// chapters layered on top of it.
//
// The whole subsystem is built so that new kinds of memory cost one line of code:
//   * `event_type` is a free string, never an enum - no schema change to add one.
//   * everything type-specific lives in the `detail` JSON payload.
//   * every capture point funnels through RecordBotEvent(), so a new hook is a one-liner.
//   * unknown event types are CAPTURED by default; config can only deny types
//     (OllamaChat.Memory.Disabled), never allow-list them.
//   * the summarizer and the retrieval renderer describe unknown types generically
//     (type + actor + detail fields + count), so new types reach the prompt untouched.
// --------------------------------------------

// Canonical names for the capture points that ship with the module. These are plain
// constants, not an enum and not config: any string at all is a valid event type, so a
// new capture point can invent its own without touching this list.
// Passed as the actor guid when an event has no second party. Typed rather than a bare
// 0 so it cannot be mistaken for the Player* overload.
constexpr uint64_t MEMORY_NO_ACTOR = 0;

constexpr char const* MEMORY_EVENT_KILLED         = "killed";
constexpr char const* MEMORY_EVENT_PET_KILLED     = "pet_killed";
constexpr char const* MEMORY_EVENT_KILLED_PLAYER  = "killed_player";
constexpr char const* MEMORY_EVENT_DIED           = "died";
constexpr char const* MEMORY_EVENT_QUEST_DONE     = "quest_done";
constexpr char const* MEMORY_EVENT_LEVELED_UP     = "leveled_up";
constexpr char const* MEMORY_EVENT_GOT_ITEM       = "got_item";
constexpr char const* MEMORY_EVENT_ACHIEVEMENT    = "achievement";
constexpr char const* MEMORY_EVENT_LEARNED_SPELL  = "learned_spell";
constexpr char const* MEMORY_EVENT_DUEL_REQUESTED = "duel_requested";
constexpr char const* MEMORY_EVENT_DUEL_STARTED   = "duel_started";
constexpr char const* MEMORY_EVENT_DUEL_WON       = "duel_won";
constexpr char const* MEMORY_EVENT_DUEL_LOST      = "duel_lost";
constexpr char const* MEMORY_EVENT_ATTACKED_BY    = "attacked_by";
constexpr char const* MEMORY_EVENT_GROUPED_WITH   = "grouped_with";

// One row of the episodic log.
struct BotMemoryEvent
{
    uint64_t    id          = 0;
    uint64_t    botGuid     = 0;
    time_t      timestamp   = 0;
    std::string eventType;
    uint64_t    actorGuid   = 0;
    std::string actorName;
    uint32_t    mapId       = 0;
    uint32_t    zoneId      = 0;
    uint32_t    areaId      = 0;
    float       x           = 0.0f;
    float       y           = 0.0f;
    float       z           = 0.0f;
    uint8_t     botLevel    = 0;
    uint32_t    count       = 1;
    std::string coalesceKey;    // empty: this event never coalesces
    std::string detail;         // JSON object, empty when the type carries no payload
};

// Builds a `detail` payload without pulling a JSON dependency into every hook file.
class BotMemoryDetail
{
public:
    BotMemoryDetail& Add(const std::string& key, const std::string& value);
    BotMemoryDetail& Add(const std::string& key, const char* value);

    template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
    BotMemoryDetail& Add(const std::string& key, T value)
    {
        return AddRaw(key, std::to_string(value));
    }

    // Serializes to a JSON object, or "" when nothing was added.
    std::string Dump() const;

private:
    BotMemoryDetail& AddRaw(const std::string& key, const std::string& encodedValue);

    std::vector<std::pair<std::string, std::string>> _fields;   // values already JSON-encoded
};

// --------------------------------------------
// Capture
// --------------------------------------------

// The single capture API. Records nothing unless `bot` is actually a playerbot and
// `eventType` is enabled. Cheap: extracts a plain-old-data snapshot and buffers it,
// the database write happens on the memory worker thread.
//
// Two spellings rather than an overload pair on purpose: overloading Player* against
// uint64_t makes every call site that passes a bare 0 or nullptr ambiguous, which is a
// trap for exactly the one-line-to-add-a-hook use this API exists for.
//
// Use RecordBotEvent when the other party is a player (or there is none: pass nullptr).
void RecordBotEvent(Player* bot, const std::string& eventType, Player* actor,
                    const std::string& detailJson = "", const std::string& coalesceKey = "");

// Use RecordBotEventByGuid when the other party is not a player - a creature, or just a
// name worth keeping. Pass MEMORY_NO_ACTOR when there is no guid to record.
void RecordBotEventByGuid(Player* bot, const std::string& eventType, uint64_t actorGuid, const std::string& actorName,
                          const std::string& detailJson = "", const std::string& coalesceKey = "");

// True when memory is enabled and `eventType` has not been denied in config.
bool IsBotMemoryEventEnabled(const std::string& eventType);

// Marks that this bot's death cause was already captured, so the OnPlayerJustDied
// fallback does not record a second, causeless row for the same death. A no-op for
// anyone who is not a bot.
void NoteBotDeathCauseRecorded(Player* bot);
bool ConsumeBotDeathCauseNote(Player* bot);

// True the first time this attacker is seen for this bot inside the dedupe window.
bool ShouldRecordBotAttacker(uint64_t botGuid, uint64_t attackerGuid);

// --------------------------------------------
// Lifecycle
// --------------------------------------------

void InitializeBotMemory();
void BotMemoryUpdate();             // driven from the module's periodic world tick
void FlushBotMemoryToDB();          // buffered events -> database
void RunBotMemorySummarizationPass();
void ShutdownBotMemory();

// --------------------------------------------
// Retrieval
// --------------------------------------------

// Identity line + the last few biography chapters + rarity-weighted recent events.
std::string GetBotMemoryPrompt(Player* bot);

// One line about what this bot remembers doing with `speakerGuid` - duels, fights,
// groups - or "" when they share no history. Composed after the chat history so it
// lands closest to the message being answered.
std::string GetBotSpeakerMemoryLine(Player* bot, uint64_t speakerGuid);

// Generic, type-agnostic one-line rendering of an event. Used by both the summarizer
// and retrieval so an event type nobody wrote code for still reads sensibly.
std::string DescribeBotMemoryEvent(const BotMemoryEvent& ev);

// --------------------------------------------
// Module-local hooks that exist only to feed memory
// --------------------------------------------

class MemoryOnCombat : public PlayerScript
{
public:
    MemoryOnCombat();
    void OnPlayerEnterCombat(Player* player, Unit* enemy) override;
};

class MemoryOnKilledByCreature : public PlayerScript
{
public:
    MemoryOnKilledByCreature();
    void OnPlayerKilledByCreature(Creature* killer, Player* killed) override;
};

class MemoryOnGroup : public GroupScript
{
public:
    MemoryOnGroup();
    void OnAddMember(Group* group, ObjectGuid guid) override;
};

#endif // MOD_OLLAMA_CHAT_MEMORY_H
