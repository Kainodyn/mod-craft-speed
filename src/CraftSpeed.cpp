/*
 * This file is part of mod-craft-speed, MIT licence (see LICENSE).
 *
 * Based on mod-craftspeed by Day36512 (https://github.com/Day36512/mod-craftspeed),
 * which applies one multiplier to every crafting spell. This module applies one
 * multiplier per profession and can be reloaded without a restart.
 */

/*
 * The core has no hook on a spell's cast time, so the module changes the cast
 * time entry of the profession spells, once, after the spells are loaded.
 *
 * Several spells share a SpellCastTimes.dbc entry, so each profession spell
 * gets its own copy of its entry and points to it; the original entries are
 * never written. The copies live as long as the server: on `.reload config`
 * only their CastTime is written again, from the original value, so a spell
 * being cast at that moment never reads a freed entry.
 *
 * A profession spell is, with a cast time:
 *  - a craft: a spell of a profession's skill line (SkillLineAbility) that
 *    creates or enchants an item. Class spells that create items (conjured
 *    food, healthstones) belong to no profession and are left alone;
 *  - a gathering spell: Herb Gathering and Mining (open lock, of the
 *    Herbalism or Mining skill line), Skinning, Disenchant, Prospecting and
 *    Milling. Fishing (a channel) and Pick Lock are left alone.
 *
 * The client still shows the cast time of its own Spell.dbc in tooltips; the
 * cast bar follows the server.
 */

#include "Config.h"
#include "DBCStores.h"
#include "Log.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace
{
    // One configurable group of spells: CraftSpeed.<key>.
    enum Group : uint8
    {
        GROUP_ALCHEMY,
        GROUP_BLACKSMITHING,
        GROUP_ENCHANTING,
        GROUP_ENGINEERING,
        GROUP_INSCRIPTION,
        GROUP_JEWELCRAFTING,
        GROUP_LEATHERWORKING,
        GROUP_TAILORING,
        GROUP_SMELTING,
        GROUP_COOKING,
        GROUP_FIRST_AID,
        GROUP_HERBALISM,
        GROUP_MINING,
        GROUP_SKINNING,
        GROUP_DISENCHANT,
        GROUP_PROSPECTING,
        GROUP_MILLING,
        MAX_GROUPS
    };

    constexpr char const* GroupKeys[MAX_GROUPS] =
    {
        "Alchemy", "Blacksmithing", "Enchanting", "Engineering", "Inscription",
        "Jewelcrafting", "Leatherworking", "Tailoring", "Smelting", "Cooking",
        "FirstAid", "Herbalism", "Mining", "Skinning", "Disenchant",
        "Prospecting", "Milling",
    };

    struct Profession
    {
        uint32 skill;
        Group group;
    };

    // Crafts. Mining stands for smelting here: gathering is an "open lock"
    // spell, handled below.
    constexpr Profession CraftProfessions[] =
    {
        { SKILL_ALCHEMY,        GROUP_ALCHEMY        },
        { SKILL_BLACKSMITHING,  GROUP_BLACKSMITHING  },
        { SKILL_ENCHANTING,     GROUP_ENCHANTING     },
        { SKILL_ENGINEERING,    GROUP_ENGINEERING    },
        { SKILL_INSCRIPTION,    GROUP_INSCRIPTION    },
        { SKILL_JEWELCRAFTING,  GROUP_JEWELCRAFTING  },
        { SKILL_LEATHERWORKING, GROUP_LEATHERWORKING },
        { SKILL_TAILORING,      GROUP_TAILORING      },
        { SKILL_MINING,         GROUP_SMELTING       },
        { SKILL_COOKING,        GROUP_COOKING        },
        { SKILL_FIRST_AID,      GROUP_FIRST_AID      },
    };

    struct CraftSpell
    {
        SpellCastTimesEntry* copy;
        int32 originalCastTime;
        Group group;
    };

    struct CraftSpeedState
    {
        bool enable = true;
        float defaultMultiplier = 0.5f;
        uint32 minCastTime = 0;
        float multipliers[MAX_GROUPS] = { };

        bool spellsReady = false;
        std::vector<std::unique_ptr<SpellCastTimesEntry>> copies;
        std::vector<CraftSpell> spells;
    };

    CraftSpeedState& State()
    {
        static CraftSpeedState state;
        return state;
    }

    float ReadMultiplier(std::string const& key, float fallback)
    {
        float value = sConfigMgr->GetOption<float>(key, -1.0f, false);
        if (value < 0.0f)
            return fallback;
        return std::min(value, 10.0f);
    }

    void LoadConfig()
    {
        CraftSpeedState& state = State();
        state.enable = sConfigMgr->GetOption<bool>("CraftSpeed.Enable", true);
        state.defaultMultiplier = ReadMultiplier("CraftSpeed.Default", 0.5f);
        state.minCastTime = sConfigMgr->GetOption<uint32>("CraftSpeed.MinCastTime", 0);

        for (uint8 group = 0; group < MAX_GROUPS; ++group)
            state.multipliers[group] = ReadMultiplier(std::string("CraftSpeed.") + GroupKeys[group], state.defaultMultiplier);
    }

    bool HasEffect(SpellInfo const* spellInfo, uint32 effect)
    {
        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
            if (spellInfo->Effects[i].Effect == effect)
                return true;
        return false;
    }

    bool CreatesOrEnchantsItem(SpellInfo const* spellInfo)
    {
        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
        {
            switch (spellInfo->Effects[i].Effect)
            {
                case SPELL_EFFECT_CREATE_ITEM:
                case SPELL_EFFECT_CREATE_ITEM_2:
                case SPELL_EFFECT_TRADE_SKILL:
                case SPELL_EFFECT_ENCHANT_ITEM:
                case SPELL_EFFECT_ENCHANT_ITEM_TEMPORARY:
                case SPELL_EFFECT_ENCHANT_ITEM_PRISMATIC:
                    return true;
                default:
                    break;
            }
        }
        return false;
    }

    bool IsOfSkillLine(uint32 spellId, uint32 skill)
    {
        SkillLineAbilityMapBounds bounds = sSpellMgr->GetSkillLineAbilityMapBounds(spellId);
        for (auto itr = bounds.first; itr != bounds.second; ++itr)
            if (itr->second->SkillLine == skill)
                return true;
        return false;
    }

    // The group of a profession spell, or MAX_GROUPS for any other spell.
    Group GroupOf(SpellInfo const* spellInfo)
    {
        if (HasEffect(spellInfo, SPELL_EFFECT_DISENCHANT))
            return GROUP_DISENCHANT;
        if (HasEffect(spellInfo, SPELL_EFFECT_PROSPECTING))
            return GROUP_PROSPECTING;
        if (HasEffect(spellInfo, SPELL_EFFECT_MILLING))
            return GROUP_MILLING;
        if (HasEffect(spellInfo, SPELL_EFFECT_SKINNING))
            return GROUP_SKINNING;

        if (HasEffect(spellInfo, SPELL_EFFECT_OPEN_LOCK))
        {
            if (IsOfSkillLine(spellInfo->Id, SKILL_HERBALISM))
                return GROUP_HERBALISM;
            if (IsOfSkillLine(spellInfo->Id, SKILL_MINING))
                return GROUP_MINING;
            return MAX_GROUPS;
        }

        if (!CreatesOrEnchantsItem(spellInfo))
            return MAX_GROUPS;

        for (Profession const& profession : CraftProfessions)
            if (IsOfSkillLine(spellInfo->Id, profession.skill))
                return profession.group;

        return MAX_GROUPS;
    }

    // Once, after the spells are loaded: every profession spell gets its own entry.
    void CollectSpells()
    {
        CraftSpeedState& state = State();
        for (uint32 spellId = 1; spellId < sSpellMgr->GetSpellInfoStoreSize(); ++spellId)
        {
            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo || !spellInfo->CastTimeEntry || spellInfo->CastTimeEntry->CastTime <= 0)
                continue;

            Group group = GroupOf(spellInfo);
            if (group == MAX_GROUPS)
                continue;

            state.copies.push_back(std::make_unique<SpellCastTimesEntry>(*spellInfo->CastTimeEntry));
            SpellCastTimesEntry* copy = state.copies.back().get();
            state.spells.push_back({ copy, copy->CastTime, group });
            const_cast<SpellInfo*>(spellInfo)->CastTimeEntry = copy;
        }
        state.spellsReady = true;
    }

    void Apply()
    {
        CraftSpeedState& state = State();
        if (!state.spellsReady)
            return;

        uint32 changed = 0;
        uint32 perGroup[MAX_GROUPS] = { };
        for (CraftSpell const& spell : state.spells)
        {
            ++perGroup[spell.group];

            int32 castTime = spell.originalCastTime;
            if (state.enable)
            {
                castTime = int32(float(spell.originalCastTime) * state.multipliers[spell.group]);
                if (castTime < int32(state.minCastTime))
                    castTime = std::min(int32(state.minCastTime), spell.originalCastTime);
            }

            if (castTime != spell.originalCastTime)
                ++changed;
            spell.copy->CastTime = castTime;
        }

        LOG_INFO("module", "mod-craft-speed: {} profession spells, {} with a changed cast time{}",
            state.spells.size(), changed, state.enable ? "" : " (module disabled)");

        if (state.enable)
            for (uint8 group = 0; group < MAX_GROUPS; ++group)
                LOG_INFO("module", "mod-craft-speed:   {} x{:.2f} ({} spells)",
                    GroupKeys[group], state.multipliers[group], perGroup[group]);
    }
}

class CraftSpeedWorldScript : public WorldScript
{
public:
    CraftSpeedWorldScript() : WorldScript("CraftSpeedWorldScript", { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP }) { }

    void OnAfterConfigLoad(bool reload) override
    {
        LoadConfig();
        if (reload)
            Apply();
    }

    void OnStartup() override
    {
        CollectSpells();
        Apply();
    }
};

void AddSC_craft_speed()
{
    new CraftSpeedWorldScript();
}
