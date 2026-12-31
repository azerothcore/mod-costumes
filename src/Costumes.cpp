/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by the
 * Free Software Foundation; either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "Chat.h"
#include "Costumes.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "SpellAuraEffects.h"
#include "Time/GameTime.h"

#include <boost/range/join.hpp>

struct Costume
{
    uint32 itemEntry;
    uint32 displayId;
    uint32 soundId;
    float scale;
    int32 duration;
    int64 cooldown;

    Costume(uint32 itemEntry, uint32 displayId, uint32 soundId, float scale, int32 duration, int64 cooldown)
        : itemEntry(itemEntry),
          displayId(displayId),
          soundId(soundId),
          scale(scale),
          duration(duration),
          cooldown(cooldown)
    {
    }
};

struct PlayerMorph
{
    Costume* costume;
    int32 startDelay;
    int32 durationLeft;
    bool morphed;

    PlayerMorph(Costume* costume, int32 startDelay, int32 durationLeft, bool morphed)
        : costume(costume),
        startDelay(startDelay),
        durationLeft(durationLeft),
        morphed(morphed)
    {
    }
};

struct PlayerState
{
    PlayerMorph* morph;
    std::map<uint32, int64> cooldowns;
    bool paused;

    PlayerState()
        : morph(nullptr),
          cooldowns(),
          paused(false)
    {
    }

    bool DeleteMorph()
    {
        if (morph)
        {
            delete morph;
            morph = nullptr;
            return true;
        }
        return false;
    }

    bool IsEmpty()
    {
        return morph == nullptr && cooldowns.empty();
    }

    bool UpdateCooldowns(int64 now)
    {
        bool cdRemoved = false;

        for (auto it = cooldowns.cbegin(); it != cooldowns.cend();)
        {
            if (it->second <= now)
            {
                it = cooldowns.erase(it);
                cdRemoved = true;
            }
            else
            {
                ++it;
            }
        }

        return cdRemoved;
    }
};

Costumes::Costumes()
    : PlayerScript("CostumesPlayerScript", {
        PLAYERHOOK_CAN_USE_ITEM,
        PLAYERHOOK_ON_PLAYER_ENTER_COMBAT,
        PLAYERHOOK_ON_MAP_CHANGED,
        PLAYERHOOK_ON_UPDATE
    }),
      WorldScript("CostumesWorldScript", {
        WORLDHOOK_ON_UPDATE,
        WORLDHOOK_ON_STARTUP,
        WORLDHOOK_ON_SHUTDOWN,
        WORLDHOOK_ON_AFTER_CONFIG_LOAD
      }),
      UnitScript("CostumesUnitScript", true, {
        UNITHOOK_ON_DISPLAYID_CHANGE
      }),
      enabled(false),
      costumeSpellId(0),
      defaultDuration(0),
      defaultCooldown(0),
      canUseInCombat(false),
      canUseInPvp(false),
      canUseInBg(false),
      canUseInArena(false)
{
}

bool Costumes::OnPlayerCanUseItem(Player *player, ItemTemplate const *item, InventoryResult &result)
{
    if (!enabled || !player || !item || (uint32)item->Spells[0].SpellId != (uint32)costumeSpellId)
    {
        return true;
    }

    if (!canUseInBg && player->InBattleground())
    {
        result = InventoryResult::EQUIP_ERR_CANT_DO_RIGHT_NOW;
        return false;
    }

    if (!canUseInArena && player->InArena())
    {
        result = InventoryResult::EQUIP_ERR_NOT_DURING_ARENA_MATCH;
        return false;
    }

    if (!canUseInCombat && player->IsInCombat())
    {
        result = InventoryResult::EQUIP_ERR_NOT_IN_COMBAT;
        return false;
    }

    if (!canUseInPvp && player->IsInCombat() && player->IsPvP())
    {
        result = InventoryResult::EQUIP_ERR_NOT_IN_COMBAT;
        return false;
    }

    Costume* costume = costumes[item->ItemId];
    if (!costume)
    {
        return true;
    }

    if (player->GetDisplayId() == costume->displayId)
    {
        // This specific costume is already active, demorph the player
        DemorphPlayer(player);
        return true;
    }

    ObjectGuid guid = player->GetGUID();
    if (IsCostumeOnCooldown(player, costume))
    {
        int64 cd = playerStates[guid]->cooldowns[costume->itemEntry] - GameTime::GetGameTimeMS().count();
        cd /= 1000;
        int64 hours = cd / 3600;
        int64 minutes = (cd % 3600) / 60;
        int64 seconds = cd % 60;
        std::string formattedTime;
        if (hours)
        {
            formattedTime = fmt::format("{:02}:{:02}:{:02}", hours, minutes, seconds);
        }
        else if (minutes)
        {
            formattedTime = fmt::format("{:02}:{:02}", minutes, seconds);
        }
        else
        {
            formattedTime = fmt::format("{:02}s", seconds);
        }
        ChatHandler(player->GetSession()).SendNotification("Cooldown: {}", formattedTime);

        result = InventoryResult::EQUIP_ERR_CANT_DO_RIGHT_NOW;
        return false;
    }

    float currentScale = player->GetObjectScale();
    if (IsPlayerMorphed(player))
    {
        // Already has a costume active, remove it before applying the new one
        DemorphPlayer(player);
    }

    bool delay = std::abs(currentScale - costume->scale) > 0.00001;
    if (!delay)
    {
        ApplyCostume(player, costume);
    }
    else
    {
        player->SetObjectScale(costume->scale);
    }

    int32 startDelay = delay ? 2 : 0;
    int32 duration = costume->duration < 0 ? defaultDuration : costume->duration;
    int64 cooldown = (costume->cooldown < 0 ? defaultCooldown : costume->cooldown) + startDelay;
    PlayerState *state = GetPlayerState(player);
    state->DeleteMorph();
    state->morph = new PlayerMorph(costume, startDelay * IN_MILLISECONDS, duration * IN_MILLISECONDS, !delay);
    state->cooldowns[costume->itemEntry] = GameTime::GetGameTimeMS().count() + static_cast<long long>(cooldown * IN_MILLISECONDS);

    return true;
}

void Costumes::ApplyCostume(Player* player, Costume* costume)
{
    if (!player)
        return;
    
    player->SetDisplayId(costume->displayId);
    player->SetObjectScale(costume->scale);
    player->CastSpell(player, visualSpell, TRIGGERED_FULL_MASK);
    if (costume->soundId != 0)
    {
        player->PlayDistanceSound(costume->soundId);
    }
}

void Costumes::OnPlayerEnterCombat(Player *player, Unit* enemy)
{
    if (!enabled || !player || !IsPlayerMorphed(player) || (canUseInCombat && (!enemy->IsPlayer() || canUseInPvp || enemy->IsInPartyWith(player) || enemy->IsInRaidWith(player))))
    {
        return;
    }

    playerStates[player->GetGUID()]->morph->durationLeft = 0;
}

void Costumes::OnDisplayIdChange(Unit *unit, uint32 displayId)
{
    if (!enabled || !unit || !unit->IsPlayer())
    {
        return;
    }

    Player* player = unit->ToPlayer();
    if (!IsPlayerMorphed(player))
    {
        return;
    }

    PlayerState* state = playerStates[player->GetGUID()];
    if (displayId == player->GetNativeDisplayId())
    {
        state->paused = false;
        state->morph->morphed = false;
        player->SetObjectScale(state->morph->costume->scale);
        state->morph->startDelay = 2.0f * IN_MILLISECONDS; // Remorph in 2secs
    }
    else if (displayId != state->morph->costume->displayId)
    {
        state->paused = true;
        ResetScale(player);
    }
}

void Costumes::OnPlayerMapChanged(Player* player)
{
    if (!player || !IsPlayerMorphed(player))
    {
        return;
    }

    PlayerState* state = GetPlayerState(player);

    if ((!canUseInBg && player->InBattleground()) || (!canUseInArena && player->InArena()))
    {
        state->morph->durationLeft = 0;
        return;
    }

    // Reapply the costume on map change since you get demorphed
    if (state && state->morph && state->morph->costume && state->morph->durationLeft > 2.0f * IN_MILLISECONDS)
    {
        state->morph->morphed = false;
        player->SetObjectScale(state->morph->costume->scale);
        state->morph->startDelay = 2.0f * IN_MILLISECONDS; // Remorph in 2secs
    }
}

void Costumes::OnPlayerUpdate(Player* /* player */, uint32 /* p_time */) {}

void Costumes::OnUpdate(uint32 diff)
{
    if (!enabled)
    {
        return;
    }

    int32 dt = static_cast<int32>(diff);
    int64 now = GameTime::GetGameTimeMS().count();

    for (auto it = playerStates.cbegin(); it != playerStates.cend();)
    {
        ObjectGuid guid = it->first;
        PlayerState *state = it->second;
        PlayerMorph *morph = state->morph;

        if (morph && !state->paused)
        {
            if (!morph->morphed)
            {
                morph->startDelay -= dt;
                if (morph->startDelay <= 0)
                {
                    Player* player = ObjectAccessor::FindPlayer(guid);
                    ApplyCostume(player, morph->costume);
                    morph->morphed = true;
                }
            }
            else
            {
                morph->durationLeft -= dt;
                if (morph->durationLeft <= 0)
                {
                    Player* player = ObjectAccessor::FindPlayer(guid);
                    DemorphPlayer(player);
                }
            }
        }

        if (state->UpdateCooldowns(now) && state->IsEmpty())
        {
            delete playerStates[guid];
            it = playerStates.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void Costumes::OnStartup()
{
    LoadConfig();
}

void Costumes::OnShutdown()
{
    UnloadCostumes();
}

void Costumes::OnAfterConfigLoad(bool /* reload */)
{
    LoadConfig();
}

void Costumes::DemorphPlayer(Player *player)
{
    if (!player)
    {
        return;
    }

    player->DeMorph();
    ResetScale(player);
    player->CastSpell(player, visualSpell, TRIGGERED_FULL_MASK);

    ObjectGuid guid = player->GetGUID();
    if (playerStates.find(guid) != playerStates.end())
    {
        playerStates[guid]->DeleteMorph();
    }
}

bool Costumes::IsPlayerMorphed(Player *player)
{
    ObjectGuid guid = player->GetGUID();
    return playerStates.find(guid) != playerStates.end() && playerStates[guid]->morph != nullptr;
}

bool Costumes::IsCostumeOnCooldown(Player *player, Costume *costume)
{
    ObjectGuid guid = player->GetGUID();
    if (playerStates.find(guid) == playerStates.end())
    {
        return false;
    }

    PlayerState *state = playerStates[guid];
    if (state->cooldowns.find(costume->itemEntry) == state->cooldowns.end())
    {
        return false;
    }

    int64 now = GameTime::GetGameTimeMS().count();
    return state->cooldowns[costume->itemEntry] > now;
}

PlayerState *Costumes::GetPlayerState(Player *player)
{
    ObjectGuid guid = player->GetGUID();
    if (playerStates.find(guid) == playerStates.end())
    {
        playerStates[guid] = new PlayerState();
    }

    return playerStates[guid];
}

/// Use this to reset the player's scale when morphing out of a costume instead of setting the player's scale to 1.0
/// Fixes https://github.com/azerothcore/mod-costumes/issues/12
void Costumes::ResetScale(Player* player)
{
    float scale = 1.0f;
    for (const AuraEffect* aura : boost::join(player->GetAuraEffectsByType(SPELL_AURA_MOD_SCALE), player->GetAuraEffectsByType(SPELL_AURA_MOD_SCALE_2)))
    {
        float amount = static_cast<float>(std::abs(aura->GetAmount())) / 100.0f;
        if (aura->GetAmount() < 0)
        {
            scale *= amount;
        }
        else
        {
            scale *= 1.0f + amount;
        }
    }
    player->SetObjectScale(scale);
}

void Costumes::LoadConfig()
{
    enabled = sConfigMgr->GetOption("Costumes.Enabled", true);
    costumeSpellId = sConfigMgr->GetOption<uint32>("Costumes.SpellId", 18282);
    defaultDuration = sConfigMgr->GetOption<int32>("Costumes.Duration", 60);
    defaultCooldown = sConfigMgr->GetOption<int64>("Costumes.Cooldown", 240);
    canUseInCombat = sConfigMgr->GetOption("Costumes.CanUseInCombat", false);
    canUseInPvp = sConfigMgr->GetOption("Costumes.CanUseInPvP", false);
    canUseInBg = sConfigMgr->GetOption("Costumes.CanUseInBg", false);
    canUseInArena = sConfigMgr->GetOption("Costumes.CanUseInArena", false);

    LoadCostumes();
}

void Costumes::LoadCostumes()
{
    if (!enabled)
    {
        return;
    }

    UnloadCostumes();

    QueryResult result = WorldDatabase.Query("SELECT item_entry, display_id, sound_id, scale, duration, cooldown FROM costume");
    if (!result)
    {
        return;
    }

    do
    {
        int col = 0;
        Field *fields = result->Fetch();
        uint32 itemEntry = fields[col++].Get<uint32>();
        uint32 displayId = fields[col++].Get<uint32>();
        uint32 soundId = fields[col++].Get<uint32>();
        float scale = fields[col++].Get<float>();
        int32 duration = fields[col++].Get<int32>();
        int64 cooldown = fields[col++].Get<int64>();

        Costume *costume = new Costume(itemEntry, displayId, soundId, scale, duration, cooldown);
        costumes.insert(std::make_pair(itemEntry, costume));
    } while (result->NextRow());

    return;
}

void Costumes::UnloadCostumes()
{
    for (const auto &pair : costumes)
    {
        delete pair.second;
    }
    costumes.clear();
}

void AddCostumesScripts()
{
    new Costumes();
}
