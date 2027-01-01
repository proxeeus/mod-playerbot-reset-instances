#include "Chat.h"
#include "Config.h"
#include "Creature.h"
#include "DBCStructure.h"
#include "DatabaseEnv.h"
#include "Group.h"
#include "InstanceSaveMgr.h"
#include "Log.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotMgr.h"
#include "Playerbots.h"
#include "ScriptMgr.h"
#include "ScriptedGossip.h"
#include "SpellHistory.h"
#include "SpellMgr.h"
#include "World.h"
#include <algorithm>
#include <array>
#include <vector>

namespace
{
    enum NoriolActions : uint32
    {
        ACTION_RESET_INSTANCES = 1,
        ACTION_BOOST_BOTS      = 2,
        ACTION_SKIP_OUTLAND    = 3,
        ACTION_DESCRIPTION     = 4,
        ACTION_BACK            = 5,
        ACTION_SYNC_BOTS       = 6,
        ACTION_RELIVE_DAY      = 7,
        ACTION_BORROWED_TIME   = 8,
        ACTION_CLEAR_EFFECTS   = 9
    };

    // npc_text rows shipped in data/sql/db-world/
    enum NoriolTexts : uint32
    {
        NPC_TEXT_INTRO       = 190012,
        NPC_TEXT_DESCRIPTION = 190013
    };

    enum NoriolSpells : uint32
    {
        SPELL_TIME_BENDING_FX       = 52759,
        SPELL_RESURRECTION_SICKNESS = 15007,
        SPELL_BATTLEGROUND_DESERTER = 26013,
        SPELL_DUNGEON_DESERTER      = 71041,
        SPELL_DUNGEON_COOLDOWN      = 71328
    };

    constexpr std::array<uint32, 4> LINGERING_EFFECTS =
    {
        SPELL_RESURRECTION_SICKNESS,
        SPELL_BATTLEGROUND_DESERTER,
        SPELL_DUNGEON_DESERTER,
        SPELL_DUNGEON_COOLDOWN
    };

    constexpr uint32 COPPER_PER_GOLD = 10000;
    // Highest gold cost whose copper value still fits in ModifyMoney's int32 argument.
    constexpr uint32 MAX_GOLD_COST = MAX_MONEY_AMOUNT / COPPER_PER_GOLD;

    struct ChronomancerConfig
    {
        bool Enabled = true;
        bool GoldCostEnabled = true;
        uint32 ResetCost = 10;
        uint32 BotBoostCost = 1000;
        uint32 SkipOutlandCost = 5000;
        uint32 SyncCompanionCostPerLevel = 5;
        uint32 ReliveDayCost = 50;
        uint32 BorrowedTimeCostPerLevel = 2;
        uint32 ClearEffectsCost = 20;
        uint8 SkipOutlandFromLevel = 58;
        uint8 SkipOutlandToLevel = 68;
    };

    ChronomancerConfig sChronomancerConfig;

    uint32 LoadGoldCost(char const* name, uint32 defaultValue)
    {
        uint32 cost = sConfigMgr->GetOption<uint32>(name, defaultValue);
        if (cost > MAX_GOLD_COST)
        {
            LOG_ERROR("module", "Chronomancer: {} = {} exceeds the maximum of {} gold, clamping.",
                name, cost, MAX_GOLD_COST);
            cost = MAX_GOLD_COST;
        }
        return cost;
    }

    uint8 MaxPlayerLevel()
    {
        return static_cast<uint8>(sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL));
    }

    // Only bots controlled by this player: never real players, nor bots belonging to someone else in the group.
    bool IsOwnedPlayerBot(Player* owner, Player* member)
    {
        if (!member || member == owner)
            return false;

        PlayerbotAI* botAI = sPlayerbotsMgr.GetPlayerbotAI(member);
        return botAI && botAI->IsBotAI() && botAI->GetMaster() == owner;
    }

    std::vector<Player*> GetOwnedBots(Player* owner)
    {
        std::vector<Player*> bots;
        if (Group* group = owner->GetGroup())
            for (GroupReference* itr = group->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (IsOwnedPlayerBot(owner, itr->GetSource()))
                    bots.push_back(itr->GetSource());

        return bots;
    }

    // Same logic as `.instance unbind all`: the map the target currently stands in is kept.
    void UnbindAllInstances(Player* target)
    {
        for (uint8 i = 0; i < MAX_DIFFICULTY; ++i)
        {
            BoundInstancesMap const& boundInstances =
                sInstanceSaveMgr->PlayerGetBoundInstances(target->GetGUID(), Difficulty(i));
            for (BoundInstancesMap::const_iterator itr = boundInstances.begin(); itr != boundInstances.end();)
            {
                if (itr->first != target->GetMapId())
                {
                    sInstanceSaveMgr->PlayerUnbindInstance(target->GetGUID(), itr->first, Difficulty(i), true, target);
                    itr = boundInstances.begin();
                }
                else
                    ++itr;
            }
        }
    }

    bool IsProfessionSpell(uint32 spellId)
    {
        SkillLineAbilityMapBounds bounds = sSpellMgr->GetSkillLineAbilityMapBounds(spellId);
        for (SkillLineAbilityMap::const_iterator itr = bounds.first; itr != bounds.second; ++itr)
            if (IsProfessionSkill(itr->second->SkillLine))
                return true;

        return false;
    }

    // Transmutes, Mooncloth, Spellweave... Resetting a spell's cooldown also unlinks its category cooldown.
    uint32 ClearProfessionCooldowns(Player* player)
    {
        uint32 cleared = 0;
        player->GetSpellHistory()->ResetCooldowns([&cleared](SpellHistory::CooldownStorageType::iterator itr)
        {
            if (!IsProfessionSpell(itr->first.SpellId))
                return false;

            ++cleared;
            return true;
        }, true);

        return cleared;
    }

    // Reset*QuestStatus only clears the in-memory state: like World::ResetDailyQuests, the caller deletes the rows.
    void ResetDailyAndWeeklyQuests(Player* player)
    {
        player->ResetDailyQuestStatus();
        player->ResetWeeklyQuestStatus();

        CharacterDatabasePreparedStatement* stmt =
            CharacterDatabase.GetPreparedStatement(CHAR_DEL_QUEST_STATUS_DAILY_CHAR);
        stmt->SetData(0, player->GetGUID().GetRawValue());
        CharacterDatabase.Execute(stmt);

        stmt = CharacterDatabase.GetPreparedStatement(CHAR_DEL_QUEST_STATUS_WEEKLY_CHAR);
        stmt->SetData(0, player->GetGUID().GetRawValue());
        CharacterDatabase.Execute(stmt);
    }

    bool HasLingeringEffect(Player* player)
    {
        for (uint32 spellId : LINGERING_EFFECTS)
            if (player->HasAura(spellId))
                return true;

        return false;
    }

    bool ClearLingeringEffects(Player* player)
    {
        bool cleared = false;
        for (uint32 spellId : LINGERING_EFFECTS)
        {
            if (player->HasAura(spellId))
            {
                player->RemoveAurasDueToSpell(spellId);
                cleared = true;
            }
        }

        return cleared;
    }

    // Rest bonus covering the rest of the current level, capped by the server's Rate.Rest.MaxBonus.
    float GetBorrowedTimeRestBonus(Player* player)
    {
        uint32 nextLevelXP = player->GetUInt32Value(PLAYER_NEXT_LEVEL_XP);
        uint32 currentXP = player->GetUInt32Value(PLAYER_XP);
        float remainingXP = nextLevelXP > currentXP ? float(nextLevelXP - currentXP) : 0.0f;
        float restCap = float(nextLevelXP) * sWorld->getRate(RATE_REST_MAX_BONUS) / 2;
        return std::min(remainingXP, restCap);
    }

    // Returns false (and tells the player) when they cannot afford the service.
    bool TryChargeGold(Player* player, Creature* creature, uint64 goldCost)
    {
        if (!sChronomancerConfig.GoldCostEnabled || !goldCost)
            return true;

        uint64 costInCopper = goldCost * COPPER_PER_GOLD;
        if (costInCopper > MAX_MONEY_AMOUNT || !player->HasEnoughMoney(static_cast<uint32>(costInCopper)))
        {
            creature->Say("Time magic isn't free. Come back with more gold, friend.", LANG_UNIVERSAL);
            return false;
        }

        player->ModifyMoney(-static_cast<int32>(costInCopper));
        ChatHandler(player->GetSession()).PSendSysMessage("You pay {} gold to Chronomancer Noriol.", goldCost);
        return true;
    }
}

class chronomancer_noriol : public CreatureScript
{
public:
    chronomancer_noriol() : CreatureScript("chronomancer_noriol") { }

    bool OnGossipHello(Player* player, Creature* creature) override
    {
        if (!sChronomancerConfig.Enabled)
        {
            ChatHandler(player->GetSession()).SendSysMessage("Chronomancer Noriol's powers are currently dormant.");
            CloseGossipMenuFor(player);
            return true;
        }

        ClearGossipMenuFor(player);

        // Safeguard Instance-reset and Playerbot-boosts at max level to prevent early exploits.
        if (player->GetLevel() >= MaxPlayerLevel())
        {
            AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Please unravel the threads of fate.",
                GOSSIP_SENDER_MAIN, ACTION_RESET_INSTANCES);

            if (HasBotBelowLevel(player, MaxPlayerLevel()))
                AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Please elevate the fate of my companions.",
                    GOSSIP_SENDER_MAIN, ACTION_BOOST_BOTS);
        }
        else
        {
            if (HasBotBelowLevel(player, player->GetLevel()))
                AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Please bring my companions up to my level.",
                    GOSSIP_SENDER_MAIN, ACTION_SYNC_BOTS);

            if (CanBorrowTime(player))
                AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Lend me the time I need to finish this level.",
                    GOSSIP_SENDER_MAIN, ACTION_BORROWED_TIME);
        }

        AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Let me relive this day once more.",
            GOSSIP_SENDER_MAIN, ACTION_RELIVE_DAY);

        if (HasLingeringEffectInParty(player))
            AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Rid us of these lingering afflictions.",
                GOSSIP_SENDER_MAIN, ACTION_CLEAR_EFFECTS);

        if (CanSkipOutland(player))
            AddGossipItemFor(player, GOSSIP_ICON_CHAT, "I want to assist in the Northrend campaign immediately.",
                GOSSIP_SENDER_MAIN, ACTION_SKIP_OUTLAND);

        AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Could you explain to me your purpose?",
            GOSSIP_SENDER_MAIN, ACTION_DESCRIPTION);
        SendGossipMenuFor(player, NPC_TEXT_INTRO, creature->GetGUID());
        return true;
    }

    bool OnGossipSelect(Player* player, Creature* creature, uint32 /*sender*/, uint32 action) override
    {
        ClearGossipMenuFor(player);

        if (!sChronomancerConfig.Enabled)
        {
            CloseGossipMenuFor(player);
            return true;
        }

        switch (action)
        {
            case ACTION_RESET_INSTANCES:
                ResetInstances(player, creature);
                break;
            case ACTION_BOOST_BOTS:
                BoostBots(player, creature);
                break;
            case ACTION_SYNC_BOTS:
                SyncBots(player, creature);
                break;
            case ACTION_RELIVE_DAY:
                ReliveTheDay(player, creature);
                break;
            case ACTION_BORROWED_TIME:
                BorrowTime(player, creature);
                break;
            case ACTION_CLEAR_EFFECTS:
                ClearEffects(player, creature);
                break;
            case ACTION_SKIP_OUTLAND:
                SkipOutland(player, creature);
                break;
            case ACTION_DESCRIPTION:
                AddGossipItemFor(player, GOSSIP_ICON_CHAT, "I have more questions.", GOSSIP_SENDER_MAIN, ACTION_BACK);
                SendGossipMenuFor(player, NPC_TEXT_DESCRIPTION, creature->GetGUID());
                return true;
            case ACTION_BACK:
                return OnGossipHello(player, creature);
            default:
                break;
        }

        CloseGossipMenuFor(player);
        return true;
    }

private:
    static bool HasBotBelowLevel(Player* player, uint8 level)
    {
        for (Player* bot : GetOwnedBots(player))
            if (bot->GetLevel() < level)
                return true;

        return false;
    }

    static bool HasLingeringEffectInParty(Player* player)
    {
        if (HasLingeringEffect(player))
            return true;

        for (Player* bot : GetOwnedBots(player))
            if (HasLingeringEffect(bot))
                return true;

        return false;
    }

    static bool CanBorrowTime(Player* player)
    {
        if (player->GetLevel() >= MaxPlayerLevel() || player->HasPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN))
            return false;

        return player->GetRestBonus() + 1.0f < GetBorrowedTimeRestBonus(player);
    }

    static bool CanSkipOutland(Player* player)
    {
        uint8 fromLevel = sChronomancerConfig.SkipOutlandFromLevel;
        return fromLevel && player->GetLevel() == fromLevel
            && sChronomancerConfig.SkipOutlandToLevel <= MaxPlayerLevel();
    }

    static void ResetInstances(Player* player, Creature* creature)
    {
        if (player->GetLevel() < MaxPlayerLevel())
        {
            creature->Say("Your timeline is not yet ready for this.", LANG_UNIVERSAL);
            return;
        }

        if (!TryChargeGold(player, creature, sChronomancerConfig.ResetCost))
            return;

        creature->Say("Time bends to my will. Be still... and begin anew.", LANG_UNIVERSAL);
        creature->CastSpell(player, SPELL_TIME_BENDING_FX, true);
        creature->HandleEmoteCommand(EMOTE_ONESHOT_SPELL_CAST_OMNI);

        ChatHandler handler(player->GetSession());
        UnbindAllInstances(player);

        for (Player* bot : GetOwnedBots(player))
        {
            UnbindAllInstances(bot);
            handler.PSendSysMessage("{}'s timeline has also been reset.", bot->GetName());
        }

        handler.SendSysMessage("Your timeline has been reset.");
    }

    static void BoostBots(Player* player, Creature* creature)
    {
        if (player->GetLevel() < MaxPlayerLevel())
        {
            ChatHandler(player->GetSession()).SendSysMessage("No suitable companions found to augment.");
            return;
        }

        RaiseBots(player, creature, MaxPlayerLevel(), [](uint8 /*levels*/) -> uint64
        {
            return sChronomancerConfig.BotBoostCost;
        });
    }

    static void SyncBots(Player* player, Creature* creature)
    {
        if (player->GetLevel() >= MaxPlayerLevel())
        {
            ChatHandler(player->GetSession()).SendSysMessage("No suitable companions found to augment.");
            return;
        }

        RaiseBots(player, creature, player->GetLevel(), [](uint8 levels) -> uint64
        {
            return uint64(sChronomancerConfig.SyncCompanionCostPerLevel) * levels;
        });
    }

    // Levels each owned bot below targetLevel up to it, charging per bot until the player runs out of gold.
    template <typename CostFn>
    static void RaiseBots(Player* player, Creature* creature, uint8 targetLevel, CostFn costForLevels)
    {
        ChatHandler handler(player->GetSession());
        bool raised = false;

        for (Player* bot : GetOwnedBots(player))
        {
            if (bot->GetLevel() >= targetLevel)
                continue;

            if (!TryChargeGold(player, creature, costForLevels(targetLevel - bot->GetLevel())))
                break;

            bot->GiveLevel(targetLevel);
            raised = true;
            handler.PSendSysMessage("{}'s fate has been augmented.", bot->GetName());
        }

        if (raised)
            handler.SendSysMessage("The timelines have been altered.");
        else
            handler.SendSysMessage("No suitable companions found to augment.");
    }

    static void ReliveTheDay(Player* player, Creature* creature)
    {
        if (!TryChargeGold(player, creature, sChronomancerConfig.ReliveDayCost))
            return;

        ResetDailyAndWeeklyQuests(player);
        uint32 cooldowns = ClearProfessionCooldowns(player);

        creature->Say("The sun rises once more, just for you.", LANG_UNIVERSAL);
        creature->CastSpell(player, SPELL_TIME_BENDING_FX, true);

        ChatHandler handler(player->GetSession());
        handler.SendSysMessage("Your daily and weekly quests can be completed again.");
        if (cooldowns)
            handler.PSendSysMessage("{} profession cooldown(s) have been cleared.", cooldowns);
    }

    static void BorrowTime(Player* player, Creature* creature)
    {
        if (!CanBorrowTime(player))
        {
            creature->Say("You have no need of borrowed time right now.", LANG_UNIVERSAL);
            return;
        }

        if (!TryChargeGold(player, creature, uint64(sChronomancerConfig.BorrowedTimeCostPerLevel) * player->GetLevel()))
            return;

        player->SetRestBonus(GetBorrowedTimeRestBonus(player));

        creature->Say("Take these hours, but remember: borrowed time is always repaid.", LANG_UNIVERSAL);
        creature->CastSpell(player, SPELL_TIME_BENDING_FX, true);
        ChatHandler(player->GetSession()).PSendSysMessage("You now have {} rested experience.",
            uint32(player->GetRestBonus()));
    }

    static void ClearEffects(Player* player, Creature* creature)
    {
        if (!HasLingeringEffectInParty(player))
        {
            creature->Say("No affliction lingers upon you or your companions.", LANG_UNIVERSAL);
            return;
        }

        if (!TryChargeGold(player, creature, sChronomancerConfig.ClearEffectsCost))
            return;

        ChatHandler handler(player->GetSession());
        if (ClearLingeringEffects(player))
            handler.SendSysMessage("Your lingering afflictions have faded.");

        for (Player* bot : GetOwnedBots(player))
            if (ClearLingeringEffects(bot))
                handler.PSendSysMessage("{}'s lingering afflictions have faded.", bot->GetName());

        creature->Say("What was done is now undone.", LANG_UNIVERSAL);
    }

    static void SkipOutland(Player* player, Creature* creature)
    {
        if (!CanSkipOutland(player))
        {
            creature->Say("Your timeline no longer allows this jump.", LANG_UNIVERSAL);
            return;
        }

        if (!TryChargeGold(player, creature, sChronomancerConfig.SkipOutlandCost))
            return;

        player->GiveLevel(sChronomancerConfig.SkipOutlandToLevel);
        player->UpdateSkillsToMaxSkillsForLevel();
        player->SetFullHealth();
        if (player->getPowerType() == POWER_MANA)
            player->SetPower(POWER_MANA, player->GetMaxPower(POWER_MANA));

        creature->Say("Your fate has been fast-forwarded.", LANG_UNIVERSAL);
    }
};

class chronomancer_noriol_world : public WorldScript
{
public:
    chronomancer_noriol_world() : WorldScript("chronomancer_noriol_world") { }

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        ChronomancerConfig config;
        config.Enabled = sConfigMgr->GetOption<bool>("Chronomancer.EnableModule", true);
        config.GoldCostEnabled = sConfigMgr->GetOption<bool>("Chronomancer.EnableGoldCost", true);
        config.ResetCost = LoadGoldCost("Chronomancer.GoldCostAmount", 10);
        config.BotBoostCost = LoadGoldCost("Chronomancer.BotBoostCostAmount", 1000);
        config.SkipOutlandCost = LoadGoldCost("Chronomancer.SkipOutlandCostAmount", 5000);
        config.SyncCompanionCostPerLevel = LoadGoldCost("Chronomancer.SyncCompanionCostPerLevel", 5);
        config.ReliveDayCost = LoadGoldCost("Chronomancer.ReliveDayCostAmount", 50);
        config.BorrowedTimeCostPerLevel = LoadGoldCost("Chronomancer.BorrowedTimeCostPerLevel", 2);
        config.ClearEffectsCost = LoadGoldCost("Chronomancer.ClearEffectsCostAmount", 20);

        uint32 fromLevel = sConfigMgr->GetOption<uint32>("Chronomancer.SkipOutlandFromLevel", 58);
        uint32 toLevel = sConfigMgr->GetOption<uint32>("Chronomancer.SkipOutlandToLevel", 68);
        if (fromLevel && (toLevel <= fromLevel || toLevel > STRONG_MAX_LEVEL))
        {
            LOG_ERROR("module", "Chronomancer: invalid Outland skip levels ({} -> {}), disabling the Outland skip.",
                fromLevel, toLevel);
            fromLevel = 0;
        }
        config.SkipOutlandFromLevel = static_cast<uint8>(fromLevel);
        config.SkipOutlandToLevel = static_cast<uint8>(toLevel);

        sChronomancerConfig = config;
    }
};

void Addmod_playerbot_reset_instancesScripts()
{
    new chronomancer_noriol();
    new chronomancer_noriol_world();
}
