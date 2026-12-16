#pragma once

#include "Bag.h"
#include "CellImpl.h"
#include "Chat.h"
#include "CoaSpecLookup.h"
#include "CoaSpecStatWeights.h"
#include "Config.h"
#include "GameObject.h"
#include "GridNotifiersImpl.h"
#include "Group.h"
#include "MotionMaster.h"
#include "PathGenerator.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellMgr.h"
#include "WorldScript.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include "ObjectAccessor.h"
#include <map>
#include <optional>
#include <set>
#include <sstream>

namespace CoaBuff
{
struct Options
{
    bool enabled, alts, shared, masterFirst, reusableFirst, professions, food, feasts, flasks, elixirs, scrolls;
    uint32 duration, reserve, limit;
    float range, distance;
    std::set<uint32> blacklist;
};

inline Options config{};

class Settings : public WorldScript
{
public:
    Settings() : WorldScript("CoaBuffSettings", {WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}

    void OnAfterConfigLoad(bool) override
    {
        auto read = [](std::string key, auto value)
        {
            return sConfigMgr->GetOption<decltype(value)>("AiPlayerbot.BuffConsumables." + key, value);
        };
        config = {read("Enabled", true), read("AltBotsOnly", true), read("UseMasterInventory", true),
                  read("PreferMasterInventory", false), read("PreferReusable", true), read("UseProfessionItems", true),
                  read("UseFood", true), read("UseFeasts", true), read("UseFlasks", true), read("UseElixirs", true),
                  read("UseScrolls", true), read("MinDurationSeconds", 600u), read("MasterReserve", 0u),
                  read("MaxItemsPerBot", 5u), read("FeastRange", 30.f), read("MaxDistance", 50.f), {}};
        std::istringstream list(read("Blacklist", std::string{}));
        for (std::string part; std::getline(list, part, ',');)
        {
            std::istringstream token(part);
            uint32 id;
            if (token >> id)
                config.blacklist.insert(id);
        }
    }
};

constexpr uint32 North = 47499;
constexpr uint32 WellFed = 1001;
constexpr unsigned Battle = 1, Guardian = 2, Both = 3, Meal = 4;

constexpr bool Share(bool enabled, bool alt, bool reusable, bool bound)
{
    return enabled && alt && !reusable && !bound;
}

constexpr uint32 Available(uint32 count, uint32 reserve)
{
    return count > reserve ? count - reserve : 0;
}

static_assert(!Share(true, false, false, false));
static_assert(!Share(true, true, true, false));
static_assert(!Share(true, true, false, true));
static_assert(Available(1, 2) == 0 && Available(3, 2) == 1);

inline unsigned Slots(uint32 id)
{
    unsigned slots = 0;
    auto [first, last] = sSpellMgr->GetSpellSpellGroupMapBounds(id);
    for (; first != last; ++first)
    {
        uint32 group = first->second;
        if (group == WellFed)
            slots |= Meal;
        if (group == SPELL_GROUP_ELIXIR_BATTLE || group == SPELL_GROUP_ELIXIR_GUARDIAN)
            slots |= group;
    }
    return slots;
}

constexpr bool Overlap(unsigned active, unsigned candidate)
{
    return (active & candidate) != 0;
}

static_assert(Overlap(Both, Battle) && Overlap(Guardian, Both) && Overlap(Meal, Meal));
static_assert(!Overlap(Battle, Guardian) && !Overlap(Both, Meal));

inline bool Conflict(SpellInfo const* a, SpellInfo const* b)
{
    return a->Id == b->Id || a->IsRankOf(b) || Overlap(Slots(a->Id), Slots(b->Id)) ||
           a->IsAuraExclusiveBySpecificWith(b) || a->IsAuraExclusiveBySpecificPerCasterWith(b) ||
           sSpellMgr->CheckSpellGroupStackRules(a, b) != SPELL_GROUP_STACK_RULE_DEFAULT;
}

inline bool Active(Player* bot, SpellInfo const* aura)
{
    bool meal = Slots(aura->Id) == Meal;
    for (auto const& [id, app] : bot->GetAppliedAuras())
    {
        auto existing = app->GetBase()->GetSpellInfo();
        if (Conflict(aura, existing))
            return true;
        if (meal)
            for (auto const& e : existing->Effects)
                if (e.ApplyAuraName == SPELL_AURA_PERIODIC_TRIGGER_SPELL && Slots(e.TriggerSpell) == Meal)
                    return true;
    }
    return false;
}

inline float Weight(Player* bot, StatsType stat)
{
    if (auto spec = GetCoaSpecStrategyFor(bot))
        if (auto stats = GetCoaSpecStats(spec->classId, spec->specId))
        {
            for (unsigned i = 0; i < stats->count; ++i)
                if (stats->weights[i].stat == stat)
                    return std::max(0.f, stats->weights[i].weight);
            return 0;
        }
    bool caster = PlayerbotAI::IsCaster(bot) || PlayerbotAI::IsHeal(bot);
    switch (stat)
    {
        case STATS_TYPE_STAMINA: return PlayerbotAI::IsTank(bot) ? 2.f : 0.f;
        case STATS_TYPE_SPELL_POWER:
        case STATS_TYPE_INTELLECT: return caster;
        case STATS_TYPE_SPIRIT:
        case STATS_TYPE_MANA_REGENERATION: return PlayerbotAI::IsHeal(bot);
        case STATS_TYPE_STRENGTH:
        case STATS_TYPE_AGILITY:
        case STATS_TYPE_ATTACK_POWER: return !caster;
        case STATS_TYPE_ARMOR:
        case STATS_TYPE_DEFENSE: return PlayerbotAI::IsTank(bot);
        default: return 1;
    }
}

inline std::optional<float> Score(Player* bot, SpellInfo const* aura)
{
    if (!aura || !aura->IsPositive() || aura->GetDuration() / 1000 < int64(config.duration))
        return std::nullopt;
    float score = 0;
    bool ap = false;
    for (auto const& effect : aura->Effects)
    {
        if (!effect.Effect)
            continue;
        if (effect.Effect != SPELL_EFFECT_APPLY_AURA)
            return std::nullopt;
        StatsType stat;
        switch (effect.ApplyAuraName)
        {
            case SPELL_AURA_MOD_STAT:
            {
                constexpr StatsType stats[] = {STATS_TYPE_STRENGTH, STATS_TYPE_AGILITY, STATS_TYPE_STAMINA,
                                               STATS_TYPE_INTELLECT, STATS_TYPE_SPIRIT};
                if (uint32(effect.MiscValue) >= std::size(stats))
                    return std::nullopt;
                stat = stats[effect.MiscValue];
                break;
            }
            case SPELL_AURA_MOD_ATTACK_POWER:
            case SPELL_AURA_MOD_RANGED_ATTACK_POWER:
                if (ap)
                    continue;
                ap = true;
                stat = STATS_TYPE_ATTACK_POWER;
                break;
            case SPELL_AURA_ASCENSION_MOD_SPELL_POWER_FLAT:
            case SPELL_AURA_MOD_DAMAGE_DONE: stat = STATS_TYPE_SPELL_POWER; break;
            case SPELL_AURA_MOD_HEALING_DONE: stat = STATS_TYPE_HEAL_POWER; break;
            case SPELL_AURA_MOD_INCREASE_HEALTH:
            case SPELL_AURA_MOD_INCREASE_HEALTH_2: stat = STATS_TYPE_STAMINA; break;
            case SPELL_AURA_MOD_POWER_REGEN: stat = STATS_TYPE_MANA_REGENERATION; break;
            case SPELL_AURA_MOD_RESISTANCE: stat = STATS_TYPE_ARMOR; break;
            case SPELL_AURA_MOD_RATING:
                if (effect.MiscValue & (1 << CR_DEFENSE_SKILL))
                    stat = STATS_TYPE_DEFENSE;
                else if (effect.MiscValue & (7 << CR_CRIT_MELEE))
                    stat = STATS_TYPE_CRIT;
                else if (effect.MiscValue & (7 << CR_HIT_MELEE))
                    stat = STATS_TYPE_HIT;
                else if (effect.MiscValue & (7 << CR_HASTE_MELEE))
                    stat = STATS_TYPE_HASTE;
                else
                    return std::nullopt;
                break;
            default: return std::nullopt;
        }
        int32 amount = effect.CalcValue(bot);
        if (amount < 0)
            return std::nullopt;
        score += Weight(bot, stat) * amount;
    }
    return score;
}

struct Choice
{
    ObjectGuid bot, feast;
    uint32 item = 0, spell = 0;
    SpellInfo const* aura = nullptr;
    unsigned slots = 0;
    bool shared = false, reusable = false;
    float score = 0;
};

inline SpellInfo const* Result(Player* bot, uint32 entry, SpellInfo const* spell)
{
    if (entry == North)
    {
        bool magic = bot->SpellBaseDamageBonusDone(SPELL_SCHOOL_MASK_MAGIC) > bot->GetTotalAttackPowerValue(BASE_ATTACK);
        switch (bot->getClass())
        {
            case CLASS_WARLOCK:
            case CLASS_MAGE:
            case CLASS_PRIEST: return sSpellMgr->GetSpellInfo(67016);
            case CLASS_DEATH_KNIGHT:
            case CLASS_WARRIOR: return sSpellMgr->GetSpellInfo(67018);
            case CLASS_ROGUE:
            case CLASS_HUNTER: return sSpellMgr->GetSpellInfo(67017);
            case CLASS_PALADIN:
            case CLASS_DRUID:
            case CLASS_SHAMAN: return nullptr;
            default: return sSpellMgr->GetSpellInfo(magic ? 67016 : 67017);
        }
    }
    SpellInfo const* result = nullptr;
    for (auto const& e : spell->Effects)
    {
        if (!e.Effect)
            continue;
        if (e.Effect == SPELL_EFFECT_APPLY_AURA &&
            (e.ApplyAuraName == SPELL_AURA_MOD_REGEN || e.ApplyAuraName == SPELL_AURA_MOD_POWER_REGEN))
            continue;
        if (e.Effect != SPELL_EFFECT_TRIGGER_SPELL && e.ApplyAuraName != SPELL_AURA_PERIODIC_TRIGGER_SPELL)
            return spell;
        auto triggered = sSpellMgr->GetSpellInfo(e.TriggerSpell);
        if (!triggered || !triggered->IsPositive())
            return nullptr;
        if (triggered->GetSpellSpecific() == SPELL_SPECIFIC_FOOD ||
            triggered->GetSpellSpecific() == SPELL_SPECIFIC_DRINK)
            continue;
        if (result)
            return nullptr;
        result = triggered;
    }
    return result ? result : spell;
}

inline bool Eligible(Player* master, Player* bot)
{
    if (!config.enabled || !master->IsInWorld() || !master->IsAlive() || master->IsInCombat() ||
        !bot || bot == master || !bot->IsInWorld() || !bot->IsAlive() || bot->IsInCombat() ||
        !master->GetGroup() || master->GetGroup() != bot->GetGroup() || bot->IsInFlight() ||
        !master->IsWithinDistInMap(bot, config.distance) || bot->IsMounted() || bot->GetVehicle())
        return false;
    auto ai = GET_PLAYERBOT_AI(bot);
    return ai && ai->GetMaster() == master && !IsSelfBot(bot) && (!config.alts || ai->IsAltBot());
}

using Bags = std::map<uint32, std::vector<Item*>>;

inline Bags Inventory(Player* owner, bool shared)
{
    Bags bags;
    auto add = [&](Item* item)
    {
        if (!item || item->IsInTrade() || item->IsWrapped() || item->GetTemplate()->Class != ITEM_CLASS_CONSUMABLE)
            return;
        if (shared && (!item->CanBeTraded() || item->IsSoulBound() || item->IsRefundable()))
            return;
        bags[item->GetEntry()].push_back(item);
    };
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        add(owner->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
    for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
        if (Bag* bag = owner->GetBagByPos(slot))
            for (uint32 i = 0; i < bag->GetBagSize(); ++i)
                add(bag->GetItemByPos(i));
    return bags;
}

inline uint32 Count(std::vector<Item*> const& items)
{
    uint32 count = 0;
    for (auto item : items)
        count += item->GetCount();
    return count;
}

inline char const* Inspect(Player* bot, Item* item, Choice& c)
{
    auto proto = item->GetTemplate();
    c.bot = bot->GetGUID();
    c.item = item->GetEntry();
    if (proto->ScriptId || proto->InventoryType != INVTYPE_NON_EQUIP)
        return "unsupported";
    if (bot->InArena() && (!proto->HasFlag(ITEM_FLAG_IGNORE_DEFAULT_ARENA_RESTRICTIONS) ||
                           proto->HasFlag(ITEM_FLAG_NOT_USEABLE_IN_ARENA)))
        return "arena";
    if (config.blacklist.count(c.item))
        return "blacklisted";
    if (proto->RequiredSkill && (!config.professions || !bot->HasSkill(proto->RequiredSkill) ||
        bot->GetSkillValue(proto->RequiredSkill) < proto->RequiredSkillRank))
        return "profession";
    if (bot->CanUseItem(proto) != EQUIP_ERR_OK || (!c.shared && bot->CanUseItem(item) != EQUIP_ERR_OK))
        return "requirements";
    switch (proto->SubClass)
    {
        case ITEM_SUBCLASS_FLASK: if (!config.flasks) return "flasks disabled"; break;
        case ITEM_SUBCLASS_ELIXIR: if (!config.elixirs) return "elixirs disabled"; break;
        case ITEM_SUBCLASS_SCROLL: if (!config.scrolls) return "scrolls disabled"; break;
        case ITEM_SUBCLASS_FOOD: if (!config.food) return "food disabled"; break;
        case ITEM_SUBCLASS_CONSUMABLE_OTHER: break;
        default: return "unsupported";
    }
    auto const& use = proto->Spells[0];
    if (use.SpellTrigger != ITEM_SPELLTRIGGER_ON_USE || use.SpellId <= 0 ||
        (use.SpellCharges != -1 && use.SpellCharges != 0))
        return "charges";
    for (unsigned i = 1; i < MAX_ITEM_PROTO_SPELLS; ++i)
        if (proto->Spells[i].SpellId)
            return "multiple spells";
    c.reusable = !use.SpellCharges;
    if (c.shared)
    {
        if (!Share(config.shared, GET_PLAYERBOT_AI(bot)->IsAltBot(), c.reusable, item->IsSoulBound()))
            return "personal only";
        ItemPosCountVec dest;
        if (bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, c.item, 1) != EQUIP_ERR_OK)
            return "no bag space";
    }
    c.spell = use.SpellId;
    auto spell = sSpellMgr->GetSpellInfo(c.spell);
    if (!spell || !spell->IsPositive() || spell->IsChanneled() || spell->CalcCastTime(bot) || spell->Speed)
        return "unsafe spell";
    c.aura = Result(bot, c.item, spell);
    auto score = Score(bot, c.aura);
    if (!score)
        return "no suitable long buff";
    // Tank gear weights can omit both outcomes of the owner's reusable alchemy flask.
    if (*score == 0 && !(c.item == North && c.reusable && !c.shared))
        return "no specialization benefit";
    c.score = *score;
    c.slots = Slots(c.aura->Id);
    if ((proto->SubClass == ITEM_SUBCLASS_FOOD) != (c.slots == Meal) ||
        (proto->SubClass == ITEM_SUBCLASS_FLASK && c.slots != Both) ||
        (proto->SubClass == ITEM_SUBCLASS_ELIXIR && !(c.slots & Both)))
        return "unknown stacking";
    if (Active(bot, c.aura) || bot->HasAura(c.spell))
        return "existing buff";
    if (bot->HasSpellCooldown(c.spell))
        return "cooldown";
    return nullptr;
}

inline bool SafePath(Player* bot, GameObject* go)
{
    if (!go || go->HasGameObjectFlag(GO_FLAG_NOT_SELECTABLE) || !go->isSpawned() || !go->GetOwnerGUID().IsPlayer() ||
        !bot->GetGroup()->IsMember(go->GetOwnerGUID()) || !bot->IsWithinDistInMap(go, config.range) ||
        !bot->IsWithinLOSInMap(go))
        return false;
    if (go->IsWithinDistInMap(bot))
        return true;
    PathGenerator path(bot);
    if (!path.CalculatePath(go->GetPositionX(), go->GetPositionY(), go->GetPositionZ()) ||
        path.GetPathType() != PATHFIND_NORMAL || path.GetPath().empty())
        return false;
    std::list<Unit*> enemies;
    float range = config.range + bot->GetMap()->GetVisibilityRange();
    Acore::AnyUnfriendlyUnitInObjectRangeCheck check(bot, bot, range);
    Acore::UnitListSearcher<Acore::AnyUnfriendlyUnitInObjectRangeCheck> searcher(bot, enemies, check);
    Cell::VisitObjects(bot, searcher, range);
    for (auto const& point : path.GetPath())
    {
        if (bot->GetDistance(point.x, point.y, point.z) > config.range)
            return false;
        for (auto unit : enemies)
            if (auto creature = unit->ToCreature())
                if (creature->IsHostileTo(bot) &&
                    creature->GetDistance(point.x, point.y, point.z) <= creature->GetAttackDistance(bot))
                    return false;
    }
    return true;
}

inline Choice Feast(Player* bot)
{
    Choice best;
    if (!config.feasts || !config.food)
        return best;
    std::list<GameObject*> objects;
    bot->GetGameObjectListWithEntryInGrid(objects, std::vector<uint32>{192625, 192675}, config.range);
    for (auto go : objects)
    {
        auto aura = sSpellMgr->GetSpellInfo(go->GetEntry() == 192675 ? 57399 : 57294);
        float score = Score(bot, aura).value_or(0.f);
        if (score > best.score && !Active(bot, aura) && SafePath(bot, go))
            best = {bot->GetGUID(), go->GetGUID(), 0, 0, aura, Meal, false, false, score};
    }
    return best;
}

using Queue = std::vector<Choice>;
struct Plan
{
    std::map<ObjectGuid, Queue> queues;
    std::map<uint32, uint32> stock, demand;
    std::set<std::string> skipped;
    uint32 feasts = 0;
};

constexpr unsigned SupplyPriority(bool shared, bool reusable, bool masterFirst, bool reusableFirst)
{
    return (shared == masterFirst ? 2 : 0) + (reusableFirst && reusable ? 1 : 0);
}

static_assert(SupplyPriority(false, false, false, true) > SupplyPriority(true, false, false, true));
static_assert(SupplyPriority(false, true, false, true) > SupplyPriority(false, false, false, true));
static_assert(SupplyPriority(true, false, true, true) > SupplyPriority(false, true, true, true));

inline Plan Prepare(Player* master, std::string const& mode, ChatHandler* chat)
{
    Plan plan;
    Queue candidates;
    auto shared = Inventory(master, true);
    std::map<uint32, uint32> remaining;
    for (GroupReference* ref = master->GetGroup()->GetFirstMember(); ref; ref = ref->next())
    {
        Player* bot = ref->GetSource();
        if (!Eligible(master, bot))
            continue;
        auto guid = bot->GetGUID();
        plan.queues[guid];
        if (mode == "status")
        {
            std::ostringstream out;
            out << bot->GetName();
            for (auto const& [id, app] : bot->GetAppliedAuras())
            {
                auto aura = app->GetBase();
                auto item = sObjectMgr->GetItemTemplate(aura->GetCastItemEntry());
                if (Slots(id) || (item && item->Class == ITEM_CLASS_CONSUMABLE))
                    out << " | " << aura->GetSpellInfo()->SpellName[0] << " " << aura->GetDuration() / 1000 << "s";
            }
            chat->SendSysMessage(out.str());
            continue;
        }
        Choice feast;
        if (mode != "flask")
            feast = Feast(bot);
        if (feast.aura)
            candidates.push_back(feast);
        auto scan = [&](Bags const& bags, bool fromMaster)
        {
            for (auto const& [entry, items] : bags)
            {
                Choice c;
                c.shared = fromMaster;
                char const* reason = Inspect(bot, items.front(), c);
                if (reason)
                {
                    if (mode == "check" && std::string_view(reason) != "unsupported")
                        plan.skipped.insert(Acore::StringFormat("{} {} ({})", bot->GetName(), entry, reason));
                    continue;
                }
                if ((mode == "food" && c.slots != Meal) || (mode == "flask" && !(c.slots & Both)))
                    continue;
                if (fromMaster)
                    remaining[entry] = Available(Count(items), config.reserve);
                else
                    plan.stock[entry] += Count(items);
                candidates.push_back(c);
            }
        };
        if (config.shared && GET_PLAYERBOT_AI(bot)->IsAltBot())
            scan(shared, true);
        scan(Inventory(bot, false), false);
    }
    for (auto [id, count] : remaining)
        plan.stock[id] += count;
    auto priority = [](Choice const& c)
    {
        return std::tuple(c.slots != Meal, !c.feast.IsEmpty(),
                          SupplyPriority(c.shared, c.reusable, config.masterFirst, config.reusableFirst));
    };
    auto benefit = [&](Choice const& c)
    {
        float extra = 0;
        if (config.limit > 1 && (c.slots == Battle || c.slots == Guardian))
            for (auto const& other : candidates)
                if (other.bot == c.bot && other.slots == (Both ^ c.slots) &&
                    (!other.shared || remaining[other.item]) && !Conflict(c.aura, other.aura))
                    extra = std::max(extra, other.score);
        return c.score + extra;
    };
    std::vector<std::pair<float, size_t>> order;
    for (size_t i = 0; i < candidates.size(); ++i)
        order.emplace_back(benefit(candidates[i]), i);
    std::stable_sort(order.begin(), order.end(), [&](auto a, auto b)
    {
        return std::pair(priority(candidates[a.second]), a.first) > std::pair(priority(candidates[b.second]), b.first);
    });
    for (auto [score, index] : order)
    {
        auto const& c = candidates[index];
        auto& queue = plan.queues[c.bot];
        if (queue.size() >= config.limit || std::any_of(queue.begin(), queue.end(), [&](Choice const& used)
            { return Conflict(c.aura, used.aura); }))
            continue;
        if (c.item)
            ++plan.demand[c.item];
        if (c.shared && !remaining[c.item])
        {
            plan.skipped.insert(Acore::StringFormat("{} reserved or allocated", c.item));
            continue;
        }
        if (c.shared)
            --remaining[c.item];
        if (c.feast)
            ++plan.feasts;
        queue.push_back(c);
    }
    return plan;
}

inline bool Use(Player* master, Player* bot, Item* source, Choice const& c)
{
    Item* item = source;
    if (c.shared)
    {
        ItemPosCountVec dest;
        if (source->GetOwnerGUID() != master->GetGUID() || !GET_PLAYERBOT_AI(bot)->IsAltBot() ||
            bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, c.item, 1) != EQUIP_ERR_OK)
            return false;
        auto portion = source->CloneItem(1, bot);
        if (!portion)
            return false;
        item = bot->StoreItem(dest, portion, true);
    }
    if (!item)
        return false;
    ObjectGuid guid = item->GetGUID();
    uint32 before = item->GetCount();
    WorldPacket packet(CMSG_USE_ITEM);
    packet << item->GetBagSlot() << item->GetSlot() << uint8(0) << c.spell << guid << uint32(0) << uint8(0);
    packet << uint32(TARGET_FLAG_UNIT) << bot->GetPackGUID();
    bot->GetSession()->HandleUseItemOpcode(packet);
    auto after = bot->GetItemByGuid(guid);
    bool spent = !after || after->GetCount() < before;
    if (c.shared)
    {
        // Only instant, single-use items enter this synchronous handoff.
        uint32 one = 1;
        if (spent)
            master->DestroyItemCount(source, one, true);
        else
            bot->DestroyItemCount(after, one, true);
    }
    return spent || (c.reusable && bot->HasAura(c.aura->Id));
}

struct Progress
{
    Queue pending;
    uint32 waits = 0;
    bool eating = false, moving = false, fallback = false;
    uint32 applied = 0;
};

struct Run : DataMap::Base
{
    std::map<ObjectGuid, Progress> bots;
    uint32 personal = 0, shared = 0, reusable = 0, feasts = 0, skipped = 0;
};

inline bool Fallback(Player* master, Player* bot, Progress& p, Run& run)
{
    if (p.moving)
    {
        bot->GetMotionMaster()->Clear();
        bot->StopMoving();
    }
    GET_PLAYERBOT_AI(bot)->SetNextCheckDelay(0);
    p.moving = p.eating = false;
    ++run.skipped;
    bot->SetStandState(UNIT_STAND_STATE_STAND);
    if (p.fallback || !config.food)
        return true;
    p.fallback = true;
    p.waits = 0;
    Choice best;
    for (bool shared : {config.masterFirst, !config.masterFirst})
    {
        if (shared && (!config.shared || !GET_PLAYERBOT_AI(bot)->IsAltBot()))
            continue;
        for (auto const& [id, items] : Inventory(shared ? master : bot, shared))
        {
            if (shared && Count(items) <= config.reserve)
                continue;
            Choice c;
            c.shared = shared;
            if (!Inspect(bot, items.front(), c) && c.slots == Meal && c.score > best.score)
                best = c;
        }
        if (best.aura)
        {
            p.pending.front() = best;
            return false;
        }
    }
    return true;
}

inline bool Step(Player* master, Player* bot, Progress& p, Run& run)
{
    Choice const& c = p.pending.front();
    auto ai = GET_PLAYERBOT_AI(bot);
    if (bot->HasAura(c.aura->Id))
    {
        if (p.moving)
            bot->GetMotionMaster()->Clear();
        if (p.eating)
        {
            ++p.applied;
            if (c.feast)
                ++run.feasts;
            bot->SetStandState(UNIT_STAND_STATE_STAND);
            ai->SetNextCheckDelay(0);
        }
        return true;
    }
    if (p.eating)
    {
        if (p.waits++ >= 20)
        {
            if (c.feast)
                return Fallback(master, bot, p, run);
            ++run.skipped;
            bot->SetStandState(UNIT_STAND_STATE_STAND);
            ai->SetNextCheckDelay(0);
            return true;
        }
        ai->SetNextCheckDelay(1500);
        return false;
    }
    if (Active(bot, c.aura))
    {
        if (p.moving)
        {
            bot->GetMotionMaster()->Clear();
            ai->SetNextCheckDelay(0);
        }
        return true;
    }
    if (bot->IsNonMeleeSpellCast(false) || bot->GetGlobalCooldownMgr().HasGlobalCooldown(c.aura))
    {
        if (++p.waits < 10)
            return false;
        ++run.skipped;
        return true;
    }
    if (c.feast)
    {
        auto go = bot->GetMap()->GetGameObject(c.feast);
        if (!config.feasts || !config.food || !SafePath(bot, go) || ++p.waits > 15)
            return Fallback(master, bot, p, run);
        ai->SetNextCheckDelay(1500);
        if (!go->IsWithinDistInMap(bot))
        {
            if (!p.moving)
                bot->GetMotionMaster()->MovePoint(0, *go, FORCED_MOVEMENT_NONE, 0.f, true, false);
            p.moving = true;
            return false;
        }
        if (p.moving)
            bot->GetMotionMaster()->Clear();
        bot->StopMoving();
        bot->SetStandState(UNIT_STAND_STATE_SIT);
        go->Use(bot);
        p.moving = false;
    }
    else
    {
        // An earlier elixir in this queue can put its compatible partner on a short category cooldown.
        if (bot->HasSpellCooldown(c.spell) && bot->GetSpellCooldownDelay(c.spell) <= 3000 && p.waits++ < 4)
            return false;
        auto bags = Inventory(c.shared ? master : bot, c.shared);
        auto& items = bags[c.item];
        Choice fresh;
        fresh.shared = c.shared;
        if (items.empty() || (c.shared && Count(items) <= config.reserve) ||
            Inspect(bot, items.front(), fresh) || fresh.aura != c.aura)
        {
            ++run.skipped;
            return true;
        }
        if (!bot->CanExecutePendingSpellCastRequest(sSpellMgr->GetSpellInfo(c.spell)))
        {
            if (++p.waits < 10)
                return false;
            ++run.skipped;
            return true;
        }
        if (c.slots == Meal)
        {
            bot->StopMoving();
            bot->SetStandState(UNIT_STAND_STATE_SIT);
        }
        if (!Use(master, bot, items.front(), c))
        {
            if (c.slots == Meal)
                bot->SetStandState(UNIT_STAND_STATE_STAND);
            ++run.skipped;
            return true;
        }
        if (c.shared)
            ++run.shared;
        else if (c.reusable)
            ++run.reusable;
        else
            ++run.personal;
        if (c.slots != Meal)
        {
            if (bot->HasAura(c.aura->Id))
                ++p.applied;
            else
                ++run.skipped;
            return true;
        }
    }
    p.eating = true;
    p.waits = 0;
    ai->SetNextCheckDelay(1500);
    return false;
}

inline constexpr char Key[] = "CoaBuff.Run";

inline void Tick(Player* master)
{
    auto run = master->CustomData.Get<Run>(Key);
    if (!run)
        return;
    bool pending = false;
    uint32 prepared = 0;
    for (auto& [guid, p] : run->bots)
    {
        if (!p.pending.empty())
        {
            auto bot = ObjectAccessor::GetPlayer(*master, guid);
            if (!Eligible(master, bot))
            {
                if (bot && GET_PLAYERBOT_AI(bot) && GET_PLAYERBOT_AI(bot)->GetMaster() == master)
                {
                    if (p.eating)
                        bot->SetStandState(UNIT_STAND_STATE_STAND);
                    if (p.moving && bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE)
                        bot->GetMotionMaster()->Clear();
                    if (p.moving || p.eating)
                        GET_PLAYERBOT_AI(bot)->SetNextCheckDelay(0);
                }
                run->skipped += p.pending.size();
                p.pending.clear();
            }
            else if (Step(master, bot, p, *run))
            {
                p.pending.erase(p.pending.begin());
                p.waits = 0;
                p.moving = p.eating = false;
            }
        }
        pending |= !p.pending.empty();
        prepared += p.applied > 0;
    }
    if (pending)
    {
        ObjectGuid guid = master->GetGUID();
        master->m_Events.AddEventAtOffset([guid]()
        {
            if (auto player = ObjectAccessor::FindPlayer(guid))
                Tick(player);
        }, Seconds(1));
        return;
    }
    ChatHandler(master->GetSession()).PSendSysMessage(
        "Buffed {}/{} bots. Personal items {}, shared {}, reusable {}, feasts {}, skipped actions {}.",
        prepared, run->bots.size(), run->personal, run->shared, run->reusable, run->feasts, run->skipped);
    master->CustomData.Erase(Key);
}

inline bool Handle(ChatHandler* chat, char const* args)
{
    auto master = chat->GetSession()->GetPlayer();
    std::string mode = args ? args : "";
    if (!mode.empty() && mode != "food" && mode != "flask" && mode != "status" && mode != "check" && mode != "supplies")
    {
        chat->SendSysMessage(".playerbots buff [check|food|flask|status|supplies]");
        return true;
    }
    if (!config.enabled || !master->GetGroup() || master->IsInCombat() || !master->IsAlive())
    {
        chat->SendSysMessage("Buff preparation requires an enabled command and a living group member out of combat.");
        return true;
    }
    if (master->CustomData.Get<Run>(Key) && mode != "status")
    {
        chat->SendSysMessage("Buff preparation already in progress.");
        return true;
    }
    Plan plan = Prepare(master, mode, chat);
    if (plan.queues.empty())
    {
        chat->SendSysMessage("No eligible controlled bots in range.");
        return true;
    }
    if (mode == "status")
        return true;
    if (mode == "supplies")
    {
        for (auto [id, stock] : plan.stock)
            chat->PSendSysMessage("{} available {}, requested {}", sObjectMgr->GetItemTemplate(id)->Name1,
                                  stock, plan.demand[id]);
        chat->PSendSysMessage("Bots planning to use a feast: {}", plan.feasts);
        return true;
    }
    if (mode == "check")
    {
        for (auto const& [guid, queue] : plan.queues)
        {
            std::ostringstream out;
            out << ObjectAccessor::GetPlayer(*master, guid)->GetName() << (queue.empty() ? " - nothing needed or available" : "");
            for (auto const& c : queue)
                if (c.feast)
                    out << " | feast";
                else
                    out << " | " << sObjectMgr->GetItemTemplate(c.item)->Name1
                        << (c.shared ? " (shared)" : c.reusable ? " (reusable)" : " (own)");
            chat->SendSysMessage(out.str());
        }
        size_t shown = 0;
        for (auto const& reason : plan.skipped)
        {
            if (shown++ == 20)
            {
                chat->PSendSysMessage("{} more skipped items", plan.skipped.size() - 20);
                break;
            }
            chat->PSendSysMessage("Skipped {}", reason);
        }
        return true;
    }
    auto run = master->CustomData.GetDefault<Run>(Key);
    for (auto& [guid, queue] : plan.queues)
        run->bots[guid].pending = std::move(queue);
    Tick(master);
    return true;
}
}
