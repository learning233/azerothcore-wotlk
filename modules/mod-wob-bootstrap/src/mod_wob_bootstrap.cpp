#include "Bag.h"
#include "Battleground.h"
#include "CharacterPackets.h"
#include "Chat.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "DatabaseScript.h"
#include "DBCStores.h"
#include "GameTime.h"
#include "Item.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectMgr.h"
#include "Opcodes.h"
#include "Optional.h"
#include "Pet.h"
#include "Player.h"
#include "RBAC.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "SpellAuraDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Trainer.h"
#include "World.h"
#include "WorldPacket.h"
#include "WorldScript.h"
#include "WorldSession.h"
#ifdef MOD_PLAYERBOTS
#include "Playerbots.h"
#endif

#include <algorithm>
#include <array>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
    struct WobBootstrapConfig
    {
        bool enabled = true;
        std::string refreshMode = "topup";
        bool glyphLibrary = true;
        bool stablePanel = true;
        bool instantWorldLogout = true;
    };

    WobBootstrapConfig LoadConfig()
    {
        WobBootstrapConfig c;
        c.enabled = sConfigMgr->GetOption<bool>("WobBootstrap.Enable", true);
        c.refreshMode = sConfigMgr->GetOption<std::string>("WobBootstrap.RefreshMode", "topup");
        c.glyphLibrary = sConfigMgr->GetOption<bool>("WobBootstrap.GlyphLibrary", true);
        c.stablePanel = sConfigMgr->GetOption<bool>("WobBootstrap.StablePanel", true);
        c.instantWorldLogout = sConfigMgr->GetOption<bool>("WobBootstrap.InstantWorldLogout", true);
        return c;
    }

    struct SupplyItem
    {
        uint32 entry;
        uint32 count;
    };

    constexpr std::array<SupplyItem, 7> SUPPLIES = {{
        { 34721, 20 }, // 霜纹绷带
        { 40771, 20 }, // 钴制破片手雷
        { 41509, 20 }, // 霜纹投网
        { 41166, 20 }, // 符文治疗注射器
        { 42545, 20 }, // 符文法力注射器
        { 43523, 80 }, // 魔法酪饼，4 组
        { 8529, 40 },  // 诺格弗格药剂，2 组
    }};

    void EnsureLevel(Player* player, bool save = true)
    {
        if (player->GetLevel() >= 80)
            return;

        player->GiveLevel(80);
        player->InitTalentForLevel();
        if (save)
            player->SaveToDB(false, false);
        LOG_INFO("module", "[mod-wob-bootstrap] {} -> level 80", player->GetName());
    }

    // 黑锋要塞内的 DK 天赋点由核心特别计算（Player::CalculateTalentsPoints）：
    // (等级-55) + 出生地任务 RewardTalents 之和，且不超过 等级-9。
    // bootstrap 直接给 80 级时一个出生地任务都没完成，80-55 = 25 点；
    // 出生地任务对每个种族的奖励天赋点合计正好 46（全表 55 点，扣掉 9 个
    // 其它种族的 "A Special Surprise" 分身），25 + 46 = 71 = 满级上限。
    // 这里只把任务标记为已完成（写入 character_queststatus_rewarded），
    // 不发物品/金币/声望；死亡战马/黑锋之门等任务奖励法术已由
    // LearnClassSkills 通过 quest_template_addon.RequiredClasses 学到。
    void EnsureDeathKnightStartQuests(Player* player, bool save = true)
    {
        if (player->getClass() != CLASS_DEATH_KNIGHT)
            return;

        uint32 raceMask = player->getRaceMask();
        uint32 marked = 0;

        for (auto const& questPair : sObjectMgr->GetQuestTemplates())
        {
            Quest const* quest = questPair.second;
            // -372 = QuestSort.dbc「死亡骑士」；出生地全部任务都在这个分类下。
            if (quest->GetZoneOrSort() != -372)
                continue;
            // 10 个 "A Special Surprise" 按种族互斥，只标本种族的那个。
            if (quest->GetAllowableRaces() && !(quest->GetAllowableRaces() & raceMask))
                continue;

            uint32 questId = questPair.first;
            if (player->IsQuestRewarded(questId))
                continue;

            // 已在任务日志里的先清掉，和 RewardQuest 的处理保持一致。
            if (player->GetQuestStatus(questId) != QUEST_STATUS_NONE)
            {
                uint16 slot = player->FindQuestSlot(questId);
                if (slot < MAX_QUEST_LOG_SIZE)
                    player->SetQuestSlot(slot, 0);
                player->RemoveActiveQuest(questId, false);
            }

            player->SetRewardedQuest(questId);
            ++marked;
        }

        if (!marked)
            return;

        if (save)
            player->SaveToDB(false, false);
        LOG_INFO("module", "[mod-wob-bootstrap] {} marked {} DK start-zone quests rewarded",
                 player->GetName(), marked);
    }

    void PrepareStartingEquipment(Player* player)
    {
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
            if (slot != EQUIPMENT_SLOT_MAINHAND && slot != EQUIPMENT_SLOT_OFFHAND && slot != EQUIPMENT_SLOT_RANGED)
                player->DestroyItem(INVENTORY_SLOT_BAG_0, slot, false);

        constexpr uint32 StarterBag = 41599;
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(StarterBag);
        if (!proto || proto->InventoryType != INVTYPE_BAG || proto->ContainerSlots != 20)
        {
            LOG_ERROR("module", "[mod-wob-bootstrap] Invalid starter bag template {}", StarterBag);
            return;
        }

        for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
        {
            std::vector<Item*> contents;
            if (Bag* old = player->GetBagByPos(slot))
            {
                if (old->GetEntry() == StarterBag)
                    continue;
                for (uint8 cell = 0; cell < old->GetBagSize(); ++cell)
                    if (Item* item = old->GetItemByPos(cell))
                        contents.push_back(item);
            }

            // DestroyItem on a bag also destroys its contents. Detach the items first.
            if (contents.size() > proto->ContainerSlots)
            {
                LOG_ERROR("module", "[mod-wob-bootstrap] {} starter bag slot {} has too many items",
                    player->GetName(), slot);
                continue;
            }
            Item* replacement = Item::CreateItem(StarterBag, 1, player);
            if (!replacement)
            {
                LOG_ERROR("module", "[mod-wob-bootstrap] Could not create starter bag for {}", player->GetName());
                continue;
            }

            for (Item* item : contents)
                player->RemoveItem(slot, item->GetSlot(), false);
            player->DestroyItem(INVENTORY_SLOT_BAG_0, slot, false);
            player->EquipItem(uint16(INVENTORY_SLOT_BAG_0) << 8 | slot, replacement, false);
            for (uint8 cell = 0; cell < contents.size(); ++cell)
            {
                uint16 pos = uint16(slot) << 8 | cell;
                player->StoreItem(ItemPosCountVec{ItemPosCount(pos, contents[cell]->GetCount())}, contents[cell], false);
            }
        }
    }

    void LearnClassSkills(Player* player)
    {
        player->LearnDefaultSkills();

        std::vector<Trainer::Trainer const*> trainers;
        bool trainersOk = true;
        try
        {
            trainers = sObjectMgr->GetClassTrainers(player->getClass());
        }
        catch (std::out_of_range const&)
        {
            LOG_ERROR("module", "[mod-wob-bootstrap] no class trainers for class {}",
                uint32(player->getClass()));
            trainersOk = false;
        }

        if (trainersOk)
        {
            bool hadNew = false;
            do
            {
                hadNew = false;
                for (Trainer::Trainer const* trainer : trainers)
                {
                    if (!trainer->IsTrainerValidForPlayer(player))
                        continue;

                    for (Trainer::Spell const& trainerSpell : trainer->GetSpells())
                    {
                        if (!trainer->CanTeachSpell(player, &trainerSpell))
                            continue;

                        if (trainerSpell.IsCastable())
                            player->CastSpell(player, trainerSpell.SpellId, true);
                        else
                            player->learnSpell(trainerSpell.SpellId, false);

                        if (!trainer->CanTeachSpell(player, &trainerSpell))
                            hadNew = true;
                    }
                }
            } while (hadNew);
        }

        for (auto const& questPair : sObjectMgr->GetQuestTemplates())
        {
            Quest const* quest = questPair.second;
            if (quest->GetRequiredClasses() && player->SatisfyQuestClass(quest, false))
                player->learnQuestRewardedSpells(quest);
        }

        // 任务 12619 奖励法术 53431 触发学习 53428（符文熔铸），但 AC 的
        // learnQuestRewardedSpells 会主动跳过 SPELL_EFFECT_TRADE_SKILL。
        // 登录时补齐 53428 与符文熔铸技能线，保证技能书/符文体系完整。
        if (player->getClass() == CLASS_DEATH_KNIGHT && !player->HasSpell(53428))
            player->learnSpell(53428, false);
    }

    // 专业只学阶位法术（学徒/大师级等）+ 拉满数值，不学制造配方：
    // 成品补给的使用只查技能数值（CanUseItem 看 RequiredSkill/RequiredSkillRank，
    // 6 种补给的 requiredspell 全是 0），配方无人消费；客户端也没有制造入口。
    void LearnProfessionRanks(Player* player, uint32 skillId)
    {
        for (uint32 rankSpell : sSpellMgr->GetSkillRankSpells(skillId))
            player->learnSpell(rankSpell);
    }

    void LearnProfessions(Player* player)
    {
        constexpr std::array<uint32, 3> skills = { 129, 197, 202 };
        for (uint32 skillId : skills)
        {
            LearnProfessionRanks(player, skillId);
            uint16 max = player->GetPureMaxSkillValue(skillId);
            player->SetSkill(skillId, player->GetSkillStep(skillId), max, max);
        }
    }

    void UnlockDualSpec(Player* player)
    {
        if (player->GetSpecsCount() < 2)
            player->UpdateSpecCount(2);

        if (!player->HasSpell(63644))
            player->learnSpell(63644);
        if (!player->HasSpell(63645))
            player->learnSpell(63645);
    }

    void EnsureRiding(Player* player)
    {
        // 骑术四档（trainer_spell 实际教学内容，不分阵营）：
        // 33388=初级75 / 33391=中级150 / 34090=高级225 / 34091=专家300。
        // 这些法术的 effect 是 SPELL_EFFECT_SKILL(118)，生效走 learnSpell -> AddSpell
        // 的 spellLearnSkill 分支（SetSkill(762, step, step*75, step*75)）；
        // 不能 CastSpell —— AC 的 Spell::EffectSkill 是空实现。
        // AddSpell 不检查前置档位，四档全学与真实训练师学满后的状态一致。
        for (uint32 spellId : { 33388u, 33391u, 34090u, 34091u })
            if (!player->HasSpell(spellId))
                player->learnSpell(spellId);

        // 寒冷天气飞行（诺森德飞行被动，68 级可学）
        if (!player->HasSpell(54197))
            player->learnSpell(54197);
    }

    // 武器技能全集（SkillLine 类别 6，id 以 SkillLine.dbc 为准）：
    // 43单手剑 44单手斧 45弓 46枪械 54单手锤 55双手剑 136法杖 160双手锤
    // 172双手斧 173匕首 176投掷武器 226弩 228魔杖 229长柄 473拳套。
    // LearnDefaultSkills 只给 playercreateinfo_skills 的种族/职业默认值（如猎人默认
    // 学不到剑）；武器大师可学的组合不在其中。不学会的话 CanUseItem 对带 RequiredSkill
    // 的武器直接拒装（NO_REQUIRED_PROFICIENCY）。LearnDefaultSkill 内部会用
    // SkillRaceClassInfo 按 种族×职业 过滤，学不了的自动跳过。
    constexpr std::array<uint32, 15> WEAPON_SKILLS = {{
        43u, 44u, 45u, 46u, 54u, 55u, 136u, 160u, 172u, 173u, 176u, 226u, 228u, 229u, 473u,
    }};

    void EnsureWeaponSkills(Player* player)
    {
        for (uint32 skillId : WEAPON_SKILLS)
            if (!player->HasSkill(skillId))
                player->LearnDefaultSkill(skillId, 0);
    }

    // 直送的坐骑（学会召唤法术，不进包）。声望/阵营/购买门槛都长在「物品」上，
    // 直接 learnSpell 法术不经过物品校验，法术本身只要求骑术（762），已学满 300。
    // 清单 = tools/export_mount_models.py 规划的 12 只；display→法术反查链见该脚本
    // 头注释（Spell.dbc aura78 MiscValue=creature entry → creature_template_model.sql
    // → CreatureDisplayInfo.dbc）。
    // 注意：其拉坦克只送**黑色**（26656，无区域限制）。红/蓝/黄/绿
    // （25953/26054/26055/26056）都带 AreaGroup=38 → 仅限安其拉区域 3428
    // 内召唤，野外骑不了，送了也没用。
    // 已移除：42776 幽灵虎（地面仅 60%）、61425/61447 旅行者的苔原猛犸象、
    // 63796 米米尔隆的头部、48025 无头骑士的坐骑（召唤 buff 图标与坐骑面板
    // 图标对不上，用户 2026-11-08 决定整只下架）。已学过的角色不做遗忘处理。
    constexpr std::array<uint32, 7> GRANTED_MOUNTS = {{
        24252u, // 迅捷祖利安猛虎（祖尔格拉布）
        24242u, // 拉扎什迅猛龙（祖尔格拉布）
        41252u, // 乌鸦之神（塞泰克大厅）
        42777u, // 迅捷幽灵虎（TCG 卡牌）
        26656u, // 黑色其拉作战坦克（全地图可骑；其余颜色仅限安其拉内）
        17229u, // 冬泉霜刃豹（声望）
        23221u, // 迅捷霜刃豹（声望）
    }};

    void EnsureMounts(Player* player)
    {
        for (uint32 spellId : GRANTED_MOUNTS)
            if (!player->HasSpell(spellId))
                player->learnSpell(spellId);
    }

    // 施法免材料：PLAYER_NO_REAGENT_COST_1..3 是 96 位法术家族掩码（竞技场准备阶段
    // 用的同一机制）。校验侧 Spell::CheckItems 与消耗侧 TakeReagents 都先走
    // CanNoReagentCast，命中即免查免扣。全 1 = 所有带家族标志的法术免材料
    // （家族标志为 0 的主要是制造业配方，本客户端无制造业入口）。字段不落库，
    // 必须每次登录都设。
    void EnsureNoReagent(Player* player)
    {
        // 萨满复生：AC Player::GetResurrectionSpellId 硬编码要求
        // HasAura(58059) || HasItemCount(17030)，不走 CanNoReagentCast。
        // 58059（新生雕文）属性 0xC0 = 被动且不显示在 Buff 栏、不占雕文槽。
        // 必须先挂 58059 再设 PLAYER_NO_REAGENT_COST_1..3，否则 AddAura 触发
        // HandleNoReagentUseAura 会覆写这 3 个字段。
        if (player->getClass() == CLASS_SHAMAN && !player->HasAura(58059))
            player->AddAura(58059, player);

        for (uint8 i = 0; i < 3; ++i)
        {
            if (player->GetUInt32Value(PLAYER_NO_REAGENT_COST_1 + i) != 0xFFFFFFFFu)
                player->SetUInt32Value(PLAYER_NO_REAGENT_COST_1 + i, 0xFFFFFFFFu);
        }
        // 清理旧版本可能残留的 46699 光环，防止锁死弹药栏并抹掉 91.5 伤害
        if (player->HasAura(46699))
            player->RemoveAura(46699);
    }

    // 补齐 PLAYER_NO_REAGENT_COST_1..3 掩码打不中的职业法术：
    //   1. SpellFamilyFlags == [0,0,0] 的 5 条职业法术（0 & 0xFFFFFFFF == 0）：
    //      1122 地狱火、29858 灵魂碎裂、19752 神圣干涉、43987/58659 召唤餐桌；
    //   2. 萨满 4 系图腾的 TotemCategory（2 大地 / 3 空气 / 4 火焰 / 5 水）：
    //      不走 CanNoReagentCast，没带圣物或图腾时无法插图腾。
    void PatchNoReagentSpellInfos()
    {
        constexpr std::array<uint32, 5> ZERO_FLAG_REAGENT_SPELLS = {{
            1122u,  // 地狱火（术士）
            29858u, // 灵魂碎裂（术士）
            19752u, // 神圣干涉（圣骑士）
            43987u, // 召唤餐桌 等级 1（法师）
            58659u, // 召唤餐桌 等级 2（法师）
        }};

        uint32 patchedReagents = 0;
        for (uint32 spellId : ZERO_FLAG_REAGENT_SPELLS)
        {
            if (SpellInfo* info = const_cast<SpellInfo*>(sSpellMgr->GetSpellInfo(spellId)))
            {
                info->Reagent.fill(0);
                info->ReagentCount.fill(0);
                ++patchedReagents;
            }
        }

        uint32 patchedTotems = 0;
        uint32 const storeSize = sSpellMgr->GetSpellInfoStoreSize();
        for (uint32 spellId = 1; spellId < storeSize; ++spellId)
        {
            SpellInfo const* cinfo = sSpellMgr->GetSpellInfo(spellId);
            if (!cinfo || cinfo->SpellFamilyName != SPELLFAMILY_SHAMAN)
                continue;

            bool changed = false;
            SpellInfo* info = const_cast<SpellInfo*>(cinfo);
            for (uint8 i = 0; i < 2; ++i)
            {
                if (info->TotemCategory[i] >= 2 && info->TotemCategory[i] <= 5)
                {
                    info->TotemCategory[i] = 0;
                    changed = true;
                }
            }
            if (changed)
                ++patchedTotems;
        }

        LOG_INFO("module",
                 "[mod-wob-bootstrap] 已免除 {} 条零家族掩码法术材料、{} 条萨满图腾道具门槛",
                 patchedReagents, patchedTotems);
    }

    // 诺格弗格药剂变骷髅（16591 -> display 7550，带 SPELL_ATTR0_NO_IMMUNITIES）：
    // 补上 SPELL_ATTR0_ALLOW_WHILE_MOUNTED，同时通过 IsInDisallowedMountForm 与
    // Spell.cpp 乘骑校验（SPELL_AURA_MOUNTED），允许变身骷髅后正常上马。
    void PatchTransformMountSpellInfos()
    {
        constexpr uint32 SPELL_NOGGENFOGGER_SKELETON = 16591u;
        if (SpellInfo* info = const_cast<SpellInfo*>(sSpellMgr->GetSpellInfo(SPELL_NOGGENFOGGER_SKELETON)))
        {
            info->Attributes |= SPELL_ATTR0_ALLOW_WHILE_MOUNTED;
            LOG_INFO("module",
                     "[mod-wob-bootstrap] 已允许变身法术 {} (骷髅) 乘骑",
                     SPELL_NOGGENFOGGER_SKELETON);
        }
    }

    // 解除 DK 10 种符文熔铸法术的「符文熔炉」(RequiresSpellFocus=1552) 限制，
    // 使 DK 在战场内也可直接施放符文熔铸。
    void PatchRuneforgeSpellInfos()
    {
        constexpr std::array<uint32, 10> RUNEFORGE_SPELLS = {{
            53323u, 53331u, 53341u, 53342u, 53343u,
            53344u, 54446u, 54447u, 62158u, 70164u,
        }};
        uint32 patched = 0;
        for (uint32 spellId : RUNEFORGE_SPELLS)
        {
            if (SpellInfo* info = const_cast<SpellInfo*>(sSpellMgr->GetSpellInfo(spellId)))
            {
                if (info->RequiresSpellFocus != 0)
                {
                    info->RequiresSpellFocus = 0;
                    ++patched;
                }
            }
        }
        LOG_INFO("module",
                 "[mod-wob-bootstrap] 已解除 {} 条 DK 符文熔铸法术的熔炉前置",
                 patched);
    }

    // 登录免费修满存量耐久损伤（耐久损失已在服务端 conf 全关，之后不再掉）
    void EnsureDurabilityFull(Player* player)
    {
        player->DurabilityRepairAll(false, 0.0f, false);
    }

    // 弹药自适应：持有弓/弩自动给并绑定冰刃箭（+91.5 DPS），持有枪械自动给并绑定碎星弹（+91.5 DPS）
    // 配合全局开启的 InfiniteAmmo.Enabled = 1，背包只需 1 发代表弹药且永不消耗。
    void EnsureAmmo(Player* player)
    {
        Item* ranged = player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED);
        if (!ranged)
        {
            if (player->GetUInt32Value(PLAYER_AMMO_ID) != 0)
                player->RemoveAmmo();
            return;
        }

        ItemTemplate const* proto = ranged->GetTemplate();
        if (!proto || proto->Class != ITEM_CLASS_WEAPON)
        {
            if (player->GetUInt32Value(PLAYER_AMMO_ID) != 0)
                player->RemoveAmmo();
            return;
        }

        uint32 ammoEntry = 0;
        switch (proto->SubClass)
        {
            case ITEM_SUBCLASS_WEAPON_BOW:
            case ITEM_SUBCLASS_WEAPON_CROSSBOW:
                ammoEntry = 52021; // 冰刃箭 (80级顶级箭矢, +91.5 DPS)
                break;
            case ITEM_SUBCLASS_WEAPON_GUN:
                ammoEntry = 52020; // 碎星弹 (80级顶级枪弹, +91.5 DPS)
                break;
            default:
                if (player->GetUInt32Value(PLAYER_AMMO_ID) != 0)
                    player->RemoveAmmo();
                return;
        }

        // 确保背包里至少有 1 发该弹药（配合 InfiniteAmmo 永远不扣减）
        // 这样 Spell::CheckCast 的 HasItemCount 检查永远通过
        if (player->GetItemCount(ammoEntry, true) == 0)
        {
            uint32 count = 1;
            player->StoreNewItemInBestSlots(ammoEntry, count);
        }

        // 激活对应弹药（赋予 +91.5 DPS 并切换射击弹道特效）
        if (player->GetUInt32Value(PLAYER_AMMO_ID) != ammoEntry)
        {
            player->SetAmmo(ammoEntry);
        }
    }

    // v2: 补骑术四档 + 寒冷天气飞行
    // v3: 学会并拉满该职业全部武器技能；直送 12 只坐骑法术
    // v4: DK 出生地任务全部标记完成，补足 46 点任务天赋（80 级共 71 点）
    constexpr uint32 BOOTSTRAP_VERSION = 4;

    std::mutex g_coreBootstrapMutex;
    std::unordered_set<ObjectGuid::LowType> g_coreBootstrappedThisSession;

    // 猎人宠物运行时状态（受 g_hunterPetStateMutex 保护，支持 MapUpdate.Threads > 1
    // 以及网络线程 CanPacketReceive 与地图线程 OnPlayerUpdate 并发访问）：
    // - happinessCheckTimer: 30 秒快乐度轮询计时器
    // - talentCleaned: 脏天赋单次清洗标记，洗完即记，换宠/下线清除
    struct HunterPetRuntimeState
    {
        uint32 happinessCheckTimer = 0;
        bool talentCleaned = false;
    };
    std::mutex g_hunterPetStateMutex;
    std::unordered_map<ObjectGuid::LowType, HunterPetRuntimeState> g_hunterPetState;

    bool IsCoreBootstrapped(Player* player)
    {
        QueryResult result = CharacterDatabase.Query(
            "SELECT version FROM mod_wob_bootstrap_done WHERE guid = {}",
            player->GetGUID().GetCounter());
        return result && result->Fetch()[0].Get<uint32>() >= BOOTSTRAP_VERSION;
    }

    void MarkCoreBootstrapped(Player* player)
    {
        CharacterDatabase.Execute(
            "INSERT INTO mod_wob_bootstrap_done (guid, version) VALUES ({}, {}) "
            "ON DUPLICATE KEY UPDATE version = VALUES(version)",
            player->GetGUID().GetCounter(), BOOTSTRAP_VERSION);
    }

    void EnsureCoreBootstrap(Player* player, bool force = false)
    {
        ObjectGuid::LowType guid = player->GetGUID().GetCounter();
        if (!force)
        {
            std::lock_guard<std::mutex> lock(g_coreBootstrapMutex);
            if (g_coreBootstrappedThisSession.contains(guid))
                return;
        }

        if (!force && IsCoreBootstrapped(player))
        {
            std::lock_guard<std::mutex> lock(g_coreBootstrapMutex);
            g_coreBootstrappedThisSession.insert(guid);
            return;
        }

        EnsureLevel(player);
        EnsureDeathKnightStartQuests(player);
        // 骑术要在职业训练师法术之前：圣骑 23214 / 术士 23161 的职业坐骑
        // trainer 前置是中级骑术 33391，先学骑术首次初始化才能学到
        EnsureRiding(player);
        EnsureMounts(player);
        LearnClassSkills(player);
        LearnProfessions(player);
        UnlockDualSpec(player);
        EnsureWeaponSkills(player);
        // 拉满全部已学的非专业/非骑术技能：武器熟练度 1/400 -> 400/400（专业已由
        // LearnProfessions 自己拉满，骑术保持 300/300）
        player->UpdateSkillsToMaxSkillsForLevel();
        player->SaveToDB(false, false);
        MarkCoreBootstrapped(player);
        {
            std::lock_guard<std::mutex> lock(g_coreBootstrapMutex);
            g_coreBootstrappedThisSession.insert(guid);
        }
    }

    uint32 CountInBackpack(Player* player, uint32 entry)
    {
        uint32 count = 0;
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        {
            if (Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (item->GetEntry() == entry)
                    count += item->GetCount();
        }
        return count;
    }

    uint32 CountBackpackSpace(Player* player, uint32 entry)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(entry);
        if (!proto)
            return 0;

        uint32 maxStack = proto->GetMaxStackSize();
        uint32 space = 0;
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        {
            Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (!item)
                space += maxStack;
            else if (item->GetEntry() == entry && item->GetCount() < maxStack)
                space += maxStack - item->GetCount();
        }
        return space;
    }

    void TopUpSupplies(Player* player)
    {
        WobBootstrapConfig cfg = LoadConfig();
        bool exact = cfg.refreshMode == "exact";

        for (SupplyItem const& supply : SUPPLIES)
        {
            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(supply.entry);
            uint32 total = player->GetItemCount(supply.entry, true);

            if (exact && total > supply.count)
            {
                player->DestroyItemCount(supply.entry, total - supply.count, true, false);
                total = supply.count;
            }

            // 只看主背包：自定义客户端的 ConsumableBar 只读 INVENTORY_SLOT_BAG_0 的 16 格。
            uint32 carried = CountInBackpack(player, supply.entry);
            if (carried >= supply.count)
                continue;

            uint32 missing = supply.count - carried;

            // MaxCount（如 43523=80）按“背包+银行”总量限制；不能把超出上限的部分
            // 反复邮寄。allowed = 还能真实增加的数量。
            uint32 allowed = missing;
            if (proto && proto->MaxCount > 0)
            {
                uint32 maxCount = uint32(proto->MaxCount);
                allowed = total >= maxCount ? 0 : (maxCount - total);
                if (allowed > missing)
                    allowed = missing;
            }
            if (allowed == 0)
                continue;

            uint32 storable = CountBackpackSpace(player, supply.entry);
            if (storable > allowed)
                storable = allowed;

            if (storable)
            {
                ItemPosCountVec dest;
                InventoryResult msg = player->CanStoreNewItem(
                    INVENTORY_SLOT_BAG_0, NULL_SLOT, dest, supply.entry, storable);

                if (msg == EQUIP_ERR_OK)
                    player->StoreNewItem(dest, supply.entry, true);
                else
                {
                    player->SendItemRetrievalMail(supply.entry, allowed);
                    LOG_INFO("module", "[mod-wob-bootstrap] {} main bag full, mailed {} x{}",
                             player->GetName(), supply.entry, allowed);
                    continue;
                }
            }

            uint32 mailed = missing - storable;
            if (mailed > allowed - storable)
                mailed = allowed - storable;
            if (mailed)
            {
                player->SendItemRetrievalMail(supply.entry, mailed);
                LOG_INFO("module", "[mod-wob-bootstrap] {} main bag full, mailed {} x{}",
                         player->GetName(), supply.entry, mailed);
            }
        }
    }

    void ApplyBootEnchant(Player* player)
    {
        Item* boots = player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_FEET);
        if (!boots)
            return;

        SpellInfo const* nitro = sSpellMgr->GetSpellInfo(55016);
        if (!nitro || !nitro->Effects[0].MiscValue)
            return;

        uint32 enchantId = nitro->Effects[0].MiscValue;
        if (boots->GetEnchantmentId(PERM_ENCHANTMENT_SLOT) == enchantId)
            return;

        boots->SetEnchantment(PERM_ENCHANTMENT_SLOT, enchantId, 0, 0, player->GetGUID());
        player->ApplyEnchantment(boots, PERM_ENCHANTMENT_SLOT, true);
        boots->SetState(ITEM_CHANGED, player);
        LOG_INFO("module", "[mod-wob-bootstrap] applied Nitro Boosts to {}", player->GetName());
    }

    bool HasAnyUnslottedHunterPet(PetStable const& stable)
    {
        for (PetStable::PetInfo const& info : stable.UnslottedPets)
            if (info.Type == HUNTER_PET)
                return true;
        return false;
    }

    bool HasDeadUnslottedHunterPet(PetStable const& stable)
    {
        for (PetStable::PetInfo const& info : stable.UnslottedPets)
            if (info.Type == HUNTER_PET && info.Health == 0)
                return true;
        return false;
    }

    // 官方口径：家族被动 + 按等级解锁的家族/默认技能。
    // 不再遍历原始 SkillLineAbility，避免把玩家天赋 aura 触发的宠物技能
    // （24394/75446/75447/75593）当家族技能白送。
    void LearnPetSkills(Pet* pet)
    {
        if (!pet)
            return;

        pet->LearnPetPassives();
        pet->InitLevelupSpellsForLevel();
    }

    // 洗掉历史上被误授的天赋：官方学天赋只认本系树（LearnPetTalent 防作弊校验），
    // 跨系/玩家系的一律是脏数据。删完调 InitTalentForLevel 对账（超标自动全额退款）。
    void CleanIllegitimatePetTalents(Pet* pet)
    {
        if (!pet || pet->getPetType() != HUNTER_PET || pet->isBeingLoaded())
            return;

        CreatureTemplate const* ci = pet->GetCreatureTemplate();
        if (!ci)
            return;

        CreatureFamilyEntry const* family = sCreatureFamilyStore.LookupEntry(ci->family);
        if (!family || family->petTalentType < 0)
            return;

        std::vector<uint32> illegitimate;
        for (auto const& spellPair : pet->m_spells)
        {
            uint32 spellId = spellPair.first;
            if (spellPair.second.state == PETSPELL_REMOVED)
                continue;
            if (GetTalentSpellCost(spellId) == 0)
                continue;

            bool legitimate = false;
            if (TalentSpellPos const* pos = GetTalentSpellPos(spellId))
            {
                if (TalentEntry const* talentInfo = sTalentStore.LookupEntry(pos->talent_id))
                {
                    if (TalentTabEntry const* tabInfo = sTalentTabStore.LookupEntry(talentInfo->TalentTab))
                        legitimate = ((1 << family->petTalentType) & tabInfo->petTalentMask) != 0;
                }
            }
            if (!legitimate)
                illegitimate.push_back(spellId);
        }

        if (!illegitimate.empty())
        {
            for (uint32 spellId : illegitimate)
                pet->unlearnSpell(spellId, false);
            LOG_INFO("module", "[mod-wob-bootstrap] removed {} illegitimate pet talents for {}",
                     illegitimate.size(), pet->GetName());
        }

        pet->InitTalentForLevel();
    }

    // 兽栏槽位：原生 characters.stable_slots 默认 0。没有槽位时
    // CMSG_STABLE_PET 的 for (freeSlot < MaxStabledPets) 一次都不进，
    // 服务端直接回 STABLE_ERR_STABLE(6) —— 客户端表现为「存放到兽栏」
    // 必失败。本服固定免费给满 4 格并落库，内存/DB 保持一致。
    void EnsureStableSlots(Player* player, PetStable& stable)
    {
        if (stable.MaxStabledPets >= MAX_PET_STABLES)
            return;

        LOG_INFO("module",
                 "[mod-wob-bootstrap] {} stable slots {} -> {}",
                 player->GetName(), stable.MaxStabledPets, MAX_PET_STABLES);
        stable.MaxStabledPets = MAX_PET_STABLES;
        CharacterDatabase.Execute(
            "UPDATE characters SET stable_slots = {} WHERE guid = {}",
            MAX_PET_STABLES, player->GetGUID().GetCounter());
    }

    bool HasFreeStableSlot(PetStable const& stable)
    {
        for (Optional<PetStable::PetInfo> const& slot : stable.StabledPets)
            if (!slot)
                return true;
        return false;
    }

    // healHealth：登录/驯服时补满生命；开兽栏/刷新只补快乐度，不免费回血。
    void EnsurePetLevel(Player* player, bool healHealth = false)
    {
        if (player->getClass() != CLASS_HUNTER)
            return;

        PetStable& stable = player->GetOrInitPetStable();
        EnsureStableSlots(player, stable);

        // 排障：把服务端 PetStable 里实际装了几只宠物打出来。
        // stabled 只在 slot 1..4 里；unslotted 是 DB slot=100 的那些
        // （原生列表最多只显示 1 只 unslotted）。
        uint32 stabled = 0;
        for (Optional<PetStable::PetInfo> const& slot : stable.StabledPets)
            if (slot)
                ++stabled;
        uint32 unslotted = 0;
        for (PetStable::PetInfo const& info : stable.UnslottedPets)
            if (info.Type == HUNTER_PET)
                ++unslotted;
        LOG_INFO("module",
                 "[mod-wob-bootstrap] hunter {} pets: current={} stabled={}/4 "
                 "unslotted={} stableSlots={}",
                 player->GetName(), stable.CurrentPet ? 1 : 0, stabled,
                 unslotted, stable.MaxStabledPets);

        // 外部模块塞进来的多只宠物通常落在 slot=100（UnslottedPets）。
        // 原生 SendStablePet 只显示 1 只 unslotted，其余在兽栏里永远看不见；
        // 这里把它们依次放进空槽（最多 4 格）并同步 DB 的 slot。
        // 关键：只移除真正搬走的条目；槽满时没搬走的必须留在 UnslottedPets，
        // 否则宠物会从内存态消失（DB 仍是 slot=100，重登后又被同样逻辑藏起来）。
        std::vector<PetStable::PetInfo> keptUnslotted;
        keptUnslotted.reserve(stable.UnslottedPets.size());
        uint8 freeSlot = 1;
        for (PetStable::PetInfo& info : stable.UnslottedPets)
        {
            // 死亡宠物（Health == 0）不允许入栏：与 AC HandleStablePet 口径一致，
            // 且留在 UnslottedPets 才能让猎人正常施放复活宠物（982）。
            if (info.Type != HUNTER_PET || info.Health == 0)
            {
                keptUnslotted.push_back(std::move(info));
                continue;
            }
            while (freeSlot <= MAX_PET_STABLES && stable.StabledPets[freeSlot - 1])
                ++freeSlot;
            if (freeSlot > MAX_PET_STABLES)
            {
                // 没有空槽：保留，等玩家腾出位置后下次开栏再收
                keptUnslotted.push_back(std::move(info));
                continue;
            }
            LOG_INFO("module",
                     "[mod-wob-bootstrap] move pet {} (entry {}) into stable slot {}",
                     info.PetNumber, info.CreatureId, freeSlot);
            CharacterDatabase.Execute(
                "UPDATE character_pet SET slot = {} WHERE owner = {} AND id = {}",
                static_cast<uint32>(freeSlot), player->GetGUID().GetCounter(),
                info.PetNumber);
            stable.StabledPets[freeSlot - 1] = std::move(info);
            ++freeSlot;
        }
        stable.UnslottedPets = std::move(keptUnslotted);

        // 先把这只猎人的所有宠物 DB 等级拉到 80（包括兽栏里未召唤的）
        CharacterDatabase.Execute(
            "UPDATE character_pet SET level = 80 WHERE owner = {} AND PetType = 1",
            player->GetGUID().GetCounter());

        // 同步内存里的 PetStable，兽栏面板直接读它，不重登也要显示 80
        if (stable.CurrentPet)
            stable.CurrentPet->Level = 80;

        for (Optional<PetStable::PetInfo>& slot : stable.StabledPets)
            if (slot)
                slot->Level = 80;

        for (PetStable::PetInfo& info : stable.UnslottedPets)
            if (info.Type == HUNTER_PET)
                info.Level = 80;

        Pet* pet = player->GetPet();
        if (!pet || pet->getPetType() != HUNTER_PET)
            return;

        if (pet->GetLevel() < 80)
        {
            pet->SetLevel(80);
            pet->InitStatsForLevel(80);
            pet->InitTalentForLevel();
        }

        LearnPetSkills(pet);
        CleanIllegitimatePetTalents(pet);
        // LearnPetPassives 走 addSpell，不发包；补一次全量，避免客户端漏掉新被动。
        if (!pet->isBeingLoaded())
            player->PetSpellInitialize();
        if (healHealth)
            pet->SetFullHealth();
        // 快乐度始终补满：客户端没有补快乐值的系统，服务端 30 秒轮询是主路径，
        // 这里作为登录/开栏兜底。
        pet->SetPower(POWER_HAPPINESS, pet->GetMaxPower(POWER_HAPPINESS));
        pet->SavePetToDB(PET_SAVE_AS_CURRENT);
    }

    // 不创建默认宠：登录时 AC 已由 Player::LoadPet 按 character_pet.slot=0
    // 恢复上次出战宠物；这里只做等级/兽栏/技能/天赋/快乐度维护。
    void MaintainHunterPet(Player* player)
    {
        if (player->getClass() != CLASS_HUNTER)
            return;

        EnsurePetLevel(player, true);
    }

    std::unordered_map<uint32, uint32> g_glyphClassMask;

    void LoadGlyphClassMask()
    {
        g_glyphClassMask.clear();
        QueryResult result = WorldDatabase.Query(
            "SELECT glyph_id, class_mask FROM mod_wob_glyph");

        if (!result)
        {
            LOG_WARN("module", "[mod-wob-bootstrap] mod_wob_glyph is empty; class check disabled");
            return;
        }

        do
        {
            Field* fields = result->Fetch();
            g_glyphClassMask[fields[0].Get<uint32>()] = fields[1].Get<uint32>();
        } while (result->NextRow());

        LOG_INFO("module", "[mod-wob-bootstrap] loaded {} glyph class masks",
                 g_glyphClassMask.size());
    }

    void ApplyGlyph(Player* player, uint8 slot, uint32 glyphId)
    {
        if (slot >= MAX_GLYPH_SLOT_INDEX)
        {
            ChatHandler(player->GetSession()).SendSysMessage("雕文槽位必须是 0..5。");
            return;
        }

        GlyphPropertiesEntry const* glyph = sGlyphPropertiesStore.LookupEntry(glyphId);
        if (!glyph)
        {
            ChatHandler(player->GetSession()).SendSysMessage("雕文不存在。");
            return;
        }

        GlyphSlotEntry const* slotEntry = sGlyphSlotStore.LookupEntry(player->GetGlyphSlot(slot));
        if (!slotEntry || glyph->TypeFlags != slotEntry->TypeFlags)
        {
            ChatHandler(player->GetSession()).SendSysMessage("该雕文与槽位类型不匹配。");
            return;
        }

        auto itr = g_glyphClassMask.find(glyphId);
        if (itr != g_glyphClassMask.end() && itr->second &&
            (itr->second & player->getClassMask()) == 0)
        {
            ChatHandler(player->GetSession()).SendSysMessage("该雕文不属于你的职业。");
            return;
        }

        for (uint8 i = 0; i < MAX_GLYPH_SLOT_INDEX; ++i)
        {
            if (i != slot && player->GetGlyph(i) == glyphId)
            {
                ChatHandler(player->GetSession()).SendSysMessage("不能重复装备相同的雕文。");
                return;
            }
        }

        if (uint32 oldGlyph = player->GetGlyph(slot))
        {
            if (GlyphPropertiesEntry const* old = sGlyphPropertiesStore.LookupEntry(oldGlyph))
            {
                player->RemoveAurasDueToSpell(old->SpellId);

                // 和 Spell::EffectApplyGlyph 一样：清掉由旧雕文触发的衍生光环
                Unit::AuraMap& ownedAuras = player->GetOwnedAuras();
                for (auto iter = ownedAuras.begin(); iter != ownedAuras.end();)
                {
                    if (SpellInfo const* triggered = iter->second->GetTriggeredByAuraSpellInfo())
                    {
                        if (triggered->Id == old->SpellId)
                        {
                            player->RemoveOwnedAura(iter);
                            continue;
                        }
                    }
                    ++iter;
                }

                player->SendLearnPacket(old->SpellId, false);
            }
        }

        player->SetGlyph(slot, glyphId, true);
        player->CastSpell(player, glyph->SpellId, true);
        player->SendLearnPacket(glyph->SpellId, true);
        player->SendTalentsInfoData(false);
        // 装卸免材料小雕文会触发 HandleNoReagentUseAura 覆写 PLAYER_NO_REAGENT_COST_1..3
        // （或摘掉新生雕文 58059），这里立即补回。
        EnsureNoReagent(player);
        ChatHandler(player->GetSession()).SendSysMessage("雕文已更新。");
    }

    // 按客户端会话语言解析生物本地化名称，找不到再回退家族名：
    // - enUS 会话直接取 CreatureTemplate::Name（英文原名在主表，不在 CreatureLocale），
    //   避免误兜底到 LOCALE_zhCN；
    // - 非 enUS 会话按 sessionLoc 查 CreatureLocale，缺译时回退 zhCN 再回退英文原名。
    std::string ResolveTamedPetName(Player* player, uint32 entry, CreatureTemplate const* ci)
    {
        std::string name;
        LocaleConstant const sessionLoc = player->GetSession()->GetSessionDbLocaleIndex();
        bool const validLoc = static_cast<uint32>(sessionLoc) < TOTAL_LOCALES;
        if (sessionLoc == LOCALE_enUS)
        {
            if (ci && !ci->Name.empty())
                return ci->Name;
            if (ci)
            {
                if (CreatureFamilyEntry const* family = sCreatureFamilyStore.LookupEntry(ci->family))
                    if (family->Name[LOCALE_enUS] && *family->Name[LOCALE_enUS])
                        return family->Name[LOCALE_enUS];
            }
            return name;
        }
        if (CreatureLocale const* cl = sObjectMgr->GetCreatureLocale(entry))
        {
            if (validLoc)
                ObjectMgr::GetLocaleString(cl->Name, sessionLoc, name);
            if (name.empty())
                ObjectMgr::GetLocaleString(cl->Name, LOCALE_zhCN, name);
        }
        if (name.empty() && ci)
        {
            if (CreatureFamilyEntry const* family = sCreatureFamilyStore.LookupEntry(ci->family))
            {
                if (validLoc && family->Name[sessionLoc] && *family->Name[sessionLoc])
                    name = family->Name[sessionLoc];
                else if (family->Name[LOCALE_zhCN] && *family->Name[LOCALE_zhCN])
                    name = family->Name[LOCALE_zhCN];
                else if (family->Name[LOCALE_enUS] && *family->Name[LOCALE_enUS])
                    name = family->Name[LOCALE_enUS];
            }
            if (name.empty() && !ci->Name.empty())
                name = ci->Name;
        }
        return name;
    }

    // 官方驯服逻辑：新宠直接成为出战宠物（EffectTameCreature / Player::CreatePet）。
    // 驯服时不允许有出战宠物或未归栏宠物；有出战宠物先提示存入兽栏（存栏需要空位）。
    bool TamePet(Player* player, uint32 entry)
    {
        if (player->getClass() != CLASS_HUNTER)
        {
            ChatHandler(player->GetSession()).SendSysMessage("只有猎人才能驯服宠物。");
            return false;
        }

        if (!player->IsAlive())
        {
            ChatHandler(player->GetSession()).SendSysMessage("死亡状态不能驯服宠物。");
            return false;
        }

        if (player->IsInCombat())
        {
            ChatHandler(player->GetSession()).SendSysMessage("战斗中不能驯服宠物。");
            return false;
        }

        CreatureTemplate const* ci = sObjectMgr->GetCreatureTemplate(entry);
        if (!ci || !ci->IsTameable(true))
        {
            ChatHandler(player->GetSession()).SendSysMessage("无法驯服该生物（必须是可驯服的野兽）。");
            return false;
        }

        if (ci->IsExotic() && !player->CanTameExoticPets())
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                "这是特殊野兽，需要点出兽王系终极天赋【野兽控制大师】才能驯服。");
            return false;
        }

        if (!ci->GetFirstValidModel())
        {
            ChatHandler(player->GetSession()).SendSysMessage("该生物没有可用模型，无法驯服。");
            return false;
        }

        PetStable& stable = player->GetOrInitPetStable();
        EnsureStableSlots(player, stable);

        bool const stableFull = !HasFreeStableSlot(stable);
        if (player->GetPet() || stable.CurrentPet)
        {
            if (stableFull)
                ChatHandler(player->GetSession()).SendSysMessage(
                    "兽栏已满（4/4）。请先放生/取出一只兽栏宠物腾出空位，或放生当前宠物，再来驯服。");
            else
                ChatHandler(player->GetSession()).SendSysMessage(
                    "请先把当前宠物存入兽栏（兽栏有空位），再来驯服。");
            return false;
        }

        if (HasAnyUnslottedHunterPet(stable))
        {
            if (HasDeadUnslottedHunterPet(stable))
                ChatHandler(player->GetSession()).SendSysMessage(
                    "你还有未复活的死亡宠物，请先施放【复活宠物】后再存入兽栏或放生，再来驯服。");
            else
                ChatHandler(player->GetSession()).SendSysMessage(
                    "你还有未归栏的宠物，请先打开兽栏存入空位（兽栏满则先放生/取出一只），再驯服。");
            return false;
        }

        if (player->IsMounted())
            player->RemoveAurasByType(SPELL_AURA_MOUNTED);

        Pet* pet = player->CreatePet(entry);
        if (!pet)
        {
            ChatHandler(player->GetSession()).SendSysMessage("驯服失败，请稍后重试。");
            return false;
        }

        // AC CreateBaseAtCreatureInfo 默认写入服务端 DBC 语言的家族名，
        // 这里改按客户端会话语言解析生物本地化名并刷新时间戳，保证出战/兽栏/宠物框语言一致。
        std::string localizedName = ResolveTamedPetName(player, entry, ci);
        if (!localizedName.empty())
        {
            pet->SetName(localizedName);
            pet->SetUInt32Value(UNIT_FIELD_PET_NAME_TIMESTAMP,
                               uint32(GameTime::GetGameTime().count()));
        }

        pet->SetLevel(80);
        pet->InitStatsForLevel(80);
        pet->InitTalentForLevel();
        pet->SetReactState(REACT_DEFENSIVE);
        LearnPetSkills(pet);
        CleanIllegitimatePetTalents(pet);
        pet->SetFullHealth();
        pet->SetPower(POWER_HAPPINESS, pet->GetMaxPower(POWER_HAPPINESS));
        pet->SavePetToDB(PET_SAVE_AS_CURRENT);
        player->PetSpellInitialize();
        player->GetSession()->SendStablePet(player->GetGUID());

        ChatHandler(player->GetSession()).SendSysMessage(
            Acore::StringFormat("已驯服【{}】作为出战宠物。", pet->GetName()));
        LOG_INFO("module", "[mod-wob-bootstrap] tamed pet {} (entry {}) for {}",
                 pet->GetName(), entry, player->GetName());
        return true;
    }

    // 只放生出战宠物。官方协议同样只支持放生世界中的宠物，
    // 兽栏里的必须先取出（兽栏放生入口已删除）。
    bool AbandonPet(Player* player, uint32 petNumber)
    {
        if (player->getClass() != CLASS_HUNTER)
            return false;

        if (!player->IsAlive())
        {
            ChatHandler(player->GetSession()).SendSysMessage("死亡状态下不能放生宠物。");
            return false;
        }

        if (player->IsInCombat())
        {
            ChatHandler(player->GetSession()).SendSysMessage("战斗中不能放生宠物。");
            return false;
        }

        Pet* currentPet = player->GetPet();
        if (currentPet && currentPet->getPetType() == HUNTER_PET &&
            currentPet->GetCharmInfo()->GetPetNumber() == petNumber)
        {
            std::string name = currentPet->GetName();
            player->RemovePet(currentPet, PET_SAVE_AS_DELETED);
            player->GetSession()->SendStablePet(player->GetGUID());
            ChatHandler(player->GetSession()).SendSysMessage(
                Acore::StringFormat("出战宠物【{}】已放生。", name));
            return true;
        }

        ChatHandler(player->GetSession()).SendSysMessage("只能放生出战宠物，兽栏宠物请先取出。");
        return false;
    }

    // 与 AC HandleListStabledPetsOpcode 一致：先清假死/坐骑，避免带马取宠删宠，
    // 然后补兽栏槽位/等级，并每次重上 aura 62757 续 2 分钟窗口。
    void SendStableList(Player* player)
    {
        if (player->getClass() != CLASS_HUNTER)
        {
            ChatHandler(player->GetSession()).SendSysMessage("只有猎人才能使用兽栏。");
            return;
        }

        if (!player->IsAlive())
        {
            ChatHandler(player->GetSession()).SendSysMessage("死亡状态下无法操作兽栏。");
            return;
        }

        if (player->IsInCombat())
        {
            ChatHandler(player->GetSession()).SendSysMessage("战斗中无法操作兽栏。");
            return;
        }

        if (player->HasUnitState(UNIT_STATE_DIED))
            player->RemoveAurasByType(SPELL_AURA_FEIGN_DEATH);
        if (player->IsMounted())
            player->RemoveAurasByType(SPELL_AURA_MOUNTED);

        // 临时收起（坐骑/载具/传送等）后如果当前宠还没恢复，开兽栏时先尝试恢复；
        // 载具/传送期间 Resummon 会自己 return，只能等状态解除。
        if (!player->GetPet() && player->GetTemporaryUnsummonedPetNumber())
            player->ResummonPetTemporaryUnSummonedIfAny();

        EnsurePetLevel(player);

        // 62757 = 召唤兽栏宠物，aura 292 = SPELL_AURA_OPEN_STABLE（2 分钟）。
        // 只在没有 aura 时才加会导致面板开久后窗口过期、列表请求静默失败；
        // 这里每次开/刷新都移除重上，续满时长。
        // AddAura 成功时 HandleAuraOpenStable 会同步发一次 SendStablePet，
        // 仅在 AddAura 失败时由模块兜底补发，避免重复下发两份列表。
        player->RemoveAurasDueToSpell(62757);
        if (!player->AddAura(62757, player))
        {
            LOG_WARN("module", "[mod-wob-bootstrap] AddAura(62757) failed for {}",
                     player->GetName());
            player->GetSession()->SendStablePet(player->GetGUID());
        }
    }

    void OpenStable(Player* player)
    {
        SendStableList(player);
    }

    void RefreshStable(Player* player)
    {
        SendStableList(player);
    }

    bool CanModifyEnchant(Player* player, char const* actionLabel)
    {
        if (!player->IsAlive())
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                Acore::StringFormat("死亡状态下无法{}。", actionLabel));
            return false;
        }
        if (player->IsInCombat())
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                Acore::StringFormat("战斗中无法{}。", actionLabel));
            return false;
        }
        return true;
    }

    void ApplySlotEnchant(Player* player, Item* item, EnchantmentSlot encSlot, uint32 enchantId, uint32 durationMs)
    {
        player->ApplyEnchantment(item, encSlot, false);
        if (enchantId > 0)
        {
            item->SetEnchantment(encSlot, enchantId, durationMs, 0, player->GetGUID());
            player->ApplyEnchantment(item, encSlot, true);
        }
        else
        {
            item->ClearEnchantment(encSlot);
        }
    }

    char const* SlotLabelZh(uint32 slot)
    {
        switch (slot)
        {
            case EQUIPMENT_SLOT_MAINHAND: return "主手";
            case EQUIPMENT_SLOT_OFFHAND: return "副手";
            case EQUIPMENT_SLOT_RANGED: return "远程";
            default: return "装备";
        }
    }

    bool IsTwoHandMeleeWeapon(ItemTemplate const* proto)
    {
        if (!proto || proto->Class != ITEM_CLASS_WEAPON)
            return false;
        if (proto->SubClass == ITEM_SUBCLASS_WEAPON_FISHING_POLE)
            return false;
        if (proto->InventoryType == INVTYPE_2HWEAPON)
            return true;
        return proto->SubClass == ITEM_SUBCLASS_WEAPON_AXE2 ||
               proto->SubClass == ITEM_SUBCLASS_WEAPON_MACE2 ||
               proto->SubClass == ITEM_SUBCLASS_WEAPON_POLEARM ||
               proto->SubClass == ITEM_SUBCLASS_WEAPON_SWORD2 ||
               proto->SubClass == ITEM_SUBCLASS_WEAPON_STAFF;
    }

    bool IsMeleeOrCasterWeapon(ItemTemplate const* proto)
    {
        if (!proto || proto->Class != ITEM_CLASS_WEAPON)
            return false;
        switch (proto->SubClass)
        {
            case ITEM_SUBCLASS_WEAPON_BOW:
            case ITEM_SUBCLASS_WEAPON_GUN:
            case ITEM_SUBCLASS_WEAPON_THROWN:
            case ITEM_SUBCLASS_WEAPON_CROSSBOW:
            case ITEM_SUBCLASS_WEAPON_WAND:
            case ITEM_SUBCLASS_WEAPON_FISHING_POLE:
                return false;
            default:
                return true;
        }
    }

    bool IsRangedGunBowCrossbow(ItemTemplate const* proto)
    {
        if (!proto || proto->Class != ITEM_CLASS_WEAPON)
            return false;
        return proto->SubClass == ITEM_SUBCLASS_WEAPON_BOW ||
               proto->SubClass == ITEM_SUBCLASS_WEAPON_GUN ||
               proto->SubClass == ITEM_SUBCLASS_WEAPON_CROSSBOW;
    }

    bool IsShieldItem(ItemTemplate const* proto)
    {
        return proto && proto->Class == ITEM_CLASS_ARMOR && proto->SubClass == ITEM_SUBCLASS_ARMOR_SHIELD;
    }

    bool HandleWobCommand(Player* player, std::string const& msg)
    {
        WobBootstrapConfig cfg = LoadConfig();
        std::istringstream iss(msg);
        std::string cmd;
        iss >> cmd;

        if (cmd == "wob_reset_talents")
        {
            if (player->IsInCombat())
            {
                ChatHandler(player->GetSession()).SendSysMessage("战斗中不能重置天赋。");
                return true;
            }
            if (player->HasUnitState(UNIT_STATE_DIED))
                player->RemoveAurasByType(SPELL_AURA_FEIGN_DEATH);

            if (player->resetTalents(true))
            {
                player->SendTalentsInfoData(false);
                player->CastSpell(player, 14867, true); // spell: "Untalent Visual Effect"
                LOG_INFO("module", "[mod-wob-bootstrap] reset talents for {}", player->GetName());
                ChatHandler(player->GetSession()).SendSysMessage("天赋已重置，点数已全部返还。");
            }
            else
            {
                ChatHandler(player->GetSession()).SendSysMessage("当前方案没有已分配的天赋点。");
            }
            return true;
        }
        if (cmd == "wob_reset_pet_talents")
        {
            if (player->getClass() != CLASS_HUNTER)
            {
                ChatHandler(player->GetSession()).SendSysMessage("只有猎人可以重置宠物天赋。");
                return true;
            }
            if (player->IsInCombat())
            {
                ChatHandler(player->GetSession()).SendSysMessage("战斗中不能重置宠物天赋。");
                return true;
            }
            Pet* pet = player->GetPet();
            if (!pet || pet->getPetType() != HUNTER_PET)
            {
                ChatHandler(player->GetSession()).SendSysMessage("当前没有出战宠物，请先召唤要重置的宠物（只重置出战宠物，兽栏中的不受影响）。");
                return true;
            }
            if (pet->resetTalents())
            {
                player->SendTalentsInfoData(true);
                player->CastSpell(player, 14867, true); // spell: "Untalent Visual Effect"
                LOG_INFO("module", "[mod-wob-bootstrap] reset talents for hunter {} current pet", player->GetName());
                ChatHandler(player->GetSession()).SendSysMessage("出战宠物的天赋已重置，点数已全部返还（兽栏中的宠物不受影响）。");
            }
            else
            {
                ChatHandler(player->GetSession()).SendSysMessage("出战宠物当前没有已分配的天赋点。");
            }
            return true;
        }
        if (cmd == "wob_poison")
        {
            if (player->getClass() != CLASS_ROGUE)
            {
                ChatHandler(player->GetSession()).SendSysMessage("只有盗贼可以涂抹毒药。");
                return true;
            }
            if (!CanModifyEnchant(player, "涂抹毒药"))
                return true;

            uint32 slot = 0;
            std::string poisonType;
            if (!(iss >> slot >> poisonType) || (slot != EQUIPMENT_SLOT_MAINHAND && slot != EQUIPMENT_SLOT_OFFHAND))
            {
                ChatHandler(player->GetSession()).SendSysMessage("用法：wob_poison <15|16> <wound|deadly|instant|crippling|mind|clear>");
                return true;
            }

            Item* weapon = player->GetItemByPos(INVENTORY_SLOT_BAG_0, static_cast<uint8>(slot));
            if (!weapon || !IsMeleeOrCasterWeapon(weapon->GetTemplate()))
            {
                ChatHandler(player->GetSession()).SendSysMessage("目标槽位没有装备可用武器。");
                return true;
            }

            struct PoisonDef { char const* key; uint32 enchantId; char const* name; };
            static constexpr std::array<PoisonDef, 5> POISONS = {{
                { "wound",     3773u, "致伤药膏 VII" },
                { "deadly",    3771u, "致命药膏 IX" },
                { "instant",   3769u, "速效药膏 IX" },
                { "crippling", 22u,   "减速药膏" },
                { "mind",      35u,   "麻痹药膏" },
            }};

            uint32 enchantId = 0;
            char const* poisonName = nullptr;
            if (poisonType != "clear")
            {
                for (PoisonDef const& p : POISONS)
                {
                    if (poisonType == p.key)
                    {
                        enchantId = p.enchantId;
                        poisonName = p.name;
                        break;
                    }
                }
                if (!enchantId)
                {
                    ChatHandler(player->GetSession()).SendSysMessage("未知毒药类型，可用：wound / deadly / instant / crippling / mind / clear");
                    return true;
                }
            }

            ApplySlotEnchant(player, weapon, TEMP_ENCHANTMENT_SLOT, enchantId, 3600 * 1000);
            if (enchantId > 0)
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("已为{}武器涂抹【{}】（持续 1 小时）。", SlotLabelZh(slot), poisonName));
            else
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("已清除{}武器的临时附魔/涂毒。", SlotLabelZh(slot)));
            return true;
        }
        if (cmd == "wob_imbue")
        {
            if (player->getClass() != CLASS_SHAMAN)
            {
                ChatHandler(player->GetSession()).SendSysMessage("只有萨满祭司可以使用武器灌魔。");
                return true;
            }
            if (!CanModifyEnchant(player, "切换武器灌魔"))
                return true;

            uint32 slot = 0;
            std::string imbueType;
            if (!(iss >> slot >> imbueType) || (slot != EQUIPMENT_SLOT_MAINHAND && slot != EQUIPMENT_SLOT_OFFHAND))
            {
                ChatHandler(player->GetSession()).SendSysMessage("用法：wob_imbue <15|16> <windfury|flametongue|frostbrand|earthliving|rockbiter|clear>");
                return true;
            }

            Item* weapon = player->GetItemByPos(INVENTORY_SLOT_BAG_0, static_cast<uint8>(slot));
            if (!weapon || !IsMeleeOrCasterWeapon(weapon->GetTemplate()))
            {
                ChatHandler(player->GetSession()).SendSysMessage("目标槽位没有装备可用武器。");
                return true;
            }

            struct ImbueDef { char const* key; uint32 enchantId; char const* name; };
            static constexpr std::array<ImbueDef, 5> IMBUES = {{
                { "windfury",    3787u, "风怒武器" },
                { "flametongue", 3781u, "火舌武器" },
                { "frostbrand",  3784u, "冰封武器" },
                { "earthliving", 3350u, "大地生命武器" },
                { "rockbiter",   3031u, "石化武器" },
            }};

            uint32 enchantId = 0;
            char const* imbueName = nullptr;
            if (imbueType != "clear")
            {
                for (ImbueDef const& im : IMBUES)
                {
                    if (imbueType == im.key)
                    {
                        enchantId = im.enchantId;
                        imbueName = im.name;
                        break;
                    }
                }
                if (!enchantId)
                {
                    ChatHandler(player->GetSession()).SendSysMessage("未知灌魔类型，可用：windfury / flametongue / frostbrand / earthliving / rockbiter / clear");
                    return true;
                }
                // 对齐 Spell::EffectEnchantItemTmp：石化武器 4 级按元素武器天赋加成映射不同附魔 ID
                if (imbueType == "rockbiter")
                {
                    if (SpellInfo const* rbBase = sSpellMgr->GetSpellInfo(10399))
                    {
                        int32 dmg = player->CalculateSpellDamage(player, rbBase, EFFECT_1);
                        uint32 rbSpellId = (dmg >= 11) ? 36760u : (dmg == 10 ? 36758u : 36761u);
                        if (SpellInfo const* rbRank = sSpellMgr->GetSpellInfo(rbSpellId))
                            if (uint32 scaledId = rbRank->Effects[0].MiscValue)
                                enchantId = scaledId;
                    }
                }
            }

            ApplySlotEnchant(player, weapon, TEMP_ENCHANTMENT_SLOT, enchantId, 1800 * 1000);
            if (enchantId > 0)
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("已为{}武器附魔【{}】（持续 30 分钟）。", SlotLabelZh(slot), imbueName));
            else
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("已清除{}武器的武器灌魔。", SlotLabelZh(slot)));
            return true;
        }
        if (cmd == "wob_rune")
        {
            if (player->getClass() != CLASS_DEATH_KNIGHT)
            {
                ChatHandler(player->GetSession()).SendSysMessage("只有死亡骑士可以熔铸符文。");
                return true;
            }
            if (!CanModifyEnchant(player, "熔铸符文"))
                return true;

            uint32 slot = 0;
            std::string runeType;
            if (!(iss >> slot >> runeType) || (slot != EQUIPMENT_SLOT_MAINHAND && slot != EQUIPMENT_SLOT_OFFHAND))
            {
                ChatHandler(player->GetSession()).SendSysMessage("用法：wob_rune <15|16> <rune|clear>");
                return true;
            }

            Item* weapon = player->GetItemByPos(INVENTORY_SLOT_BAG_0, static_cast<uint8>(slot));
            if (!weapon || !IsMeleeOrCasterWeapon(weapon->GetTemplate()))
            {
                ChatHandler(player->GetSession()).SendSysMessage("目标槽位没有装备可用武器。");
                return true;
            }

            struct RuneDef { char const* key; uint32 spellId; char const* name; };
            static constexpr std::array<RuneDef, 10> RUNES = {{
                { "fallen_crusader", 53344u, "堕落十字军符文" },
                { "razorice",        53343u, "冰锋符文" },
                { "cinderglacier",   53341u, "灰烬冰河符文" },
                { "lichbane",        53331u, "巫妖斩除符文" },
                { "swordshattering", 53323u, "裂刃符文" },
                { "spellshattering", 53342u, "法术碎裂符文" },
                { "gargoyle",        62158u, "石肤石像鬼符文" },
                { "swordbreaking",   54446u, "破刃符文" },
                { "spellbreaking",   54447u, "法术阻断符文" },
                { "nerubian",        70164u, "蛛魔甲壳符文" },
            }};

            uint32 enchantId = 0;
            char const* runeName = nullptr;
            if (runeType != "clear")
            {
                uint32 runeSpellId = 0;
                for (RuneDef const& r : RUNES)
                {
                    if (runeType == r.key)
                    {
                        runeSpellId = r.spellId;
                        runeName = r.name;
                        break;
                    }
                }
                SpellInfo const* runeSpell = runeSpellId ? sSpellMgr->GetSpellInfo(runeSpellId) : nullptr;
                if (!runeSpell)
                {
                    ChatHandler(player->GetSession()).SendSysMessage("未知符文类型。");
                    return true;
                }
                if (!weapon->IsFitToSpellRequirements(runeSpell))
                {
                    ChatHandler(player->GetSession()).SendSysMessage(
                        Acore::StringFormat("当前{}武器类型不适用【{}】（注意单/双手限制）。", SlotLabelZh(slot), runeName));
                    return true;
                }
                enchantId = runeSpell->Effects[0].MiscValue;
                if (!enchantId || !sSpellItemEnchantmentStore.LookupEntry(enchantId))
                {
                    ChatHandler(player->GetSession()).SendSysMessage("符文附魔数据异常。");
                    return true;
                }
            }

            ApplySlotEnchant(player, weapon, PERM_ENCHANTMENT_SLOT, enchantId, 0);
            if (enchantId > 0)
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("已为{}武器熔铸【{}】。", SlotLabelZh(slot), runeName));
            else
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("已清除{}武器的永久附魔/符文。", SlotLabelZh(slot)));
            return true;
        }
        if (cmd == "wob_enchant")
        {
            if (!CanModifyEnchant(player, "更换装备附魔"))
                return true;

            uint32 slot = 0;
            std::string arg;
            if (!(iss >> slot >> arg) ||
                (slot != EQUIPMENT_SLOT_MAINHAND && slot != EQUIPMENT_SLOT_OFFHAND && slot != EQUIPMENT_SLOT_RANGED))
            {
                ChatHandler(player->GetSession()).SendSysMessage("用法：wob_enchant <15|16|17> <enchantId|clear>");
                return true;
            }

            Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, static_cast<uint8>(slot));
            ItemTemplate const* proto = item ? item->GetTemplate() : nullptr;
            if (!item || !proto)
            {
                ChatHandler(player->GetSession()).SendSysMessage("目标槽位没有已装备的物品。");
                return true;
            }

            if (arg == "clear")
            {
                ApplySlotEnchant(player, item, PERM_ENCHANTMENT_SLOT, 0, 0);
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("已清除{}的永久附魔。", SlotLabelZh(slot)));
                return true;
            }

            uint32 enchantId = 0;
            try
            {
                size_t pos = 0;
                unsigned long parsed = std::stoul(arg, &pos, 10);
                if (pos != arg.size() || parsed == 0)
                    throw std::invalid_argument("bad");
                enchantId = static_cast<uint32>(parsed);
            }
            catch (...)
            {
                ChatHandler(player->GetSession()).SendSysMessage("用法：wob_enchant <15|16|17> <enchantId|clear>");
                return true;
            }

            enum class EnchantTarget : uint8
            {
                MeleeAny,
                Melee2H,
                Staff,
                Shield,
                Ranged,
            };
            struct WhitelistEnchant { uint32 id; EnchantTarget target; char const* name; };
            static constexpr std::array<WhitelistEnchant, 24> ENCHANTS = {{
                // 通用近战/法系单双手武器
                { 3789u, EnchantTarget::MeleeAny, "狂暴" },
                { 3788u, EnchantTarget::MeleeAny, "精确 (+25命中/+25爆击)" },
                { 3731u, EnchantTarget::MeleeAny, "泰坦神铁武器链" },
                { 3833u, EnchantTarget::MeleeAny, "超强潜能 (+65攻强)" },
                { 3851u, EnchantTarget::MeleeAny, "泰坦护卫 (+50耐力)" },
                { 3241u, EnchantTarget::MeleeAny, "生命护卫" },
                { 3239u, EnchantTarget::MeleeAny, "破冰" },
                { 2673u, EnchantTarget::MeleeAny, "猫鼬" },
                { 3225u, EnchantTarget::MeleeAny, "斩杀" },
                { 3790u, EnchantTarget::MeleeAny, "黑魔法" },
                { 3834u, EnchantTarget::MeleeAny, "极效法术能量 (+63法强)" },
                { 3844u, EnchantTarget::MeleeAny, "优异精神 (+45精神)" },
                { 1103u, EnchantTarget::MeleeAny, "优异敏捷 (+26敏捷)" },
                // 双手武器专用
                { 3827u, EnchantTarget::Melee2H,  "杀戮 (+110攻强)" },
                { 2670u, EnchantTarget::Melee2H,  "特效敏捷 (+35敏捷)" },
                // 法杖专用
                { 3854u, EnchantTarget::Staff,    "强效法术能量 (+81法强)" },
                // 盾牌（副手）
                { 1128u, EnchantTarget::Shield,   "盾牌 - 强效智力 (+25智力)" },
                { 1952u, EnchantTarget::Shield,   "盾牌 - 防御 (+20防御等级)" },
                { 1071u, EnchantTarget::Shield,   "盾牌 - 特效耐力 (+18耐力)" },
                { 3229u, EnchantTarget::Shield,   "盾牌 - 韧性 (+12韧性)" },
                { 3748u, EnchantTarget::Shield,   "泰坦神铁盾刺 (45-67)" },
                // 远程（弓/枪/弩）
                { 3608u, EnchantTarget::Ranged,   "寻心者瞄准镜 (+40远程爆击)" },
                { 3607u, EnchantTarget::Ranged,   "阳炎瞄准镜 (+40远程急速)" },
                { 3843u, EnchantTarget::Ranged,   "钻石折射瞄准镜 (+15伤害)" },
            }};

            WhitelistEnchant const* found = nullptr;
            for (WhitelistEnchant const& e : ENCHANTS)
            {
                if (e.id == enchantId)
                {
                    found = &e;
                    break;
                }
            }
            if (!found || !sSpellItemEnchantmentStore.LookupEntry(enchantId))
            {
                ChatHandler(player->GetSession()).SendSysMessage("该附魔不在 80 级精选白名单内。");
                return true;
            }

            bool ok = false;
            switch (found->target)
            {
                case EnchantTarget::MeleeAny:
                    ok = (slot == EQUIPMENT_SLOT_MAINHAND || slot == EQUIPMENT_SLOT_OFFHAND) && IsMeleeOrCasterWeapon(proto);
                    break;
                case EnchantTarget::Melee2H:
                    ok = (slot == EQUIPMENT_SLOT_MAINHAND || slot == EQUIPMENT_SLOT_OFFHAND) && IsTwoHandMeleeWeapon(proto);
                    break;
                case EnchantTarget::Staff:
                    ok = (slot == EQUIPMENT_SLOT_MAINHAND || slot == EQUIPMENT_SLOT_OFFHAND) &&
                         proto->Class == ITEM_CLASS_WEAPON && proto->SubClass == ITEM_SUBCLASS_WEAPON_STAFF;
                    break;
                case EnchantTarget::Shield:
                    ok = (slot == EQUIPMENT_SLOT_OFFHAND) && IsShieldItem(proto);
                    break;
                case EnchantTarget::Ranged:
                    ok = (slot == EQUIPMENT_SLOT_RANGED) && IsRangedGunBowCrossbow(proto);
                    break;
            }
            if (!ok)
            {
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("当前{}装备类型不适用附魔【{}】。", SlotLabelZh(slot), found->name));
                return true;
            }

            ApplySlotEnchant(player, item, PERM_ENCHANTMENT_SLOT, enchantId, 0);
            ChatHandler(player->GetSession()).SendSysMessage(
                Acore::StringFormat("已为{}附魔【{}】。", SlotLabelZh(slot), found->name));
            return true;
        }
        if (cmd == "wob_stable" && cfg.stablePanel)
        {
            OpenStable(player);
            return true;
        }
        if (cmd == "wob_stable_refresh" && cfg.stablePanel)
        {
            RefreshStable(player);
            return true;
        }
        if (cmd == "wob_pet_adopt")
        {
            uint32 entry = 0;
            if (!(iss >> entry) || !entry)
            {
                ChatHandler(player->GetSession()).SendSysMessage("用法：wob_pet_adopt <entry>");
                return true;
            }
            TamePet(player, entry);
            return true;
        }
        if (cmd == "wob_pet_abandon")
        {
            uint32 petNumber = 0;
            if (!(iss >> petNumber) || !petNumber)
            {
                ChatHandler(player->GetSession()).SendSysMessage("用法：wob_pet_abandon <petNumber>");
                return true;
            }
            AbandonPet(player, petNumber);
            return true;
        }
        if (cmd == "wob_boots")
        {
            ApplyBootEnchant(player);
            return true;
        }
        if (cmd == "wob_bootstrap")
        {
            if (player->GetSession()->GetSecurity() < SEC_GAMEMASTER)
                return true;

            // 强制重跑：清掉本进程 guard，并让 EnsureCoreBootstrap 跳过 DB marker 检查。
            {
                std::lock_guard<std::mutex> lock(g_coreBootstrapMutex);
                g_coreBootstrappedThisSession.erase(player->GetGUID().GetCounter());
            }
            EnsureCoreBootstrap(player, true);
            TopUpSupplies(player);
            ApplyBootEnchant(player);
            MaintainHunterPet(player);
            EnsureNoReagent(player);
            EnsureDurabilityFull(player);
            EnsureAmmo(player);
            return true;
        }
        if (cmd == "wob_bg_follow")
        {
            if (player->GetSession()->GetSecurity() < SEC_GAMEMASTER)
                return true;

#ifndef MOD_PLAYERBOTS
            ChatHandler(player->GetSession()).SendSysMessage("服务端未启用 mod-playerbots。");
            return true;
#else
            Battleground* bg = player->GetBattleground();
            if (!bg || !player->InBattleground())
            {
                ChatHandler(player->GetSession()).SendSysMessage("当前不在战场中。");
                return true;
            }

            std::string mode;
            iss >> mode;
            bool const restore = (mode == "off" || mode == "stop" || mode == "reset");

            uint32 affected = 0;
            for (auto const& [guid, member] : bg->GetPlayers())
            {
                (void)guid;
                if (!member || member == player || !member->IsInWorld() || member->GetMap() != player->GetMap())
                    continue;
                if (member->GetBgTeamId() != player->GetBgTeamId())
                    continue;

                PlayerbotAI* botAI = GET_PLAYERBOT_AI(member);
                if (!botAI)
                    continue;

                if (restore)
                {
                    botAI->SetMaster(nullptr);
                    botAI->ResetStrategies();
                }
                else
                {
                    botAI->SetMaster(player);
                    botAI->ChangeStrategy(
                        "+follow,-battleground,-warsong,-arathi,-alterac,-eye,-isle,-bg,-stay,-passive,-grind,-move from group",
                        BOT_STATE_NON_COMBAT);
                    botAI->ChangeStrategy(
                        "-warsong,-arathi,-alterac,-eye,-isle,-stay,-passive,-grind,-move from group",
                        BOT_STATE_COMBAT);
                    if (!member->IsInCombat())
                    {
                        member->StopMoving();
                        member->GetMotionMaster()->Clear();
                    }
                }
                ++affected;
            }

            if (affected == 0)
            {
                ChatHandler(player->GetSession()).SendSysMessage("战场中未找到友方机器人。");
            }
            else if (restore)
            {
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("已恢复 {} 名友方机器人的战场 AI。", affected));
            }
            else
            {
                ChatHandler(player->GetSession()).SendSysMessage(
                    Acore::StringFormat("已命令 {} 名友方机器人跟随你。", affected));
            }
            return true;
#endif
        }
        if (cmd == "wob_glyph" && cfg.glyphLibrary)
        {
            uint32 slot = 0;
            uint32 glyphId = 0;
            if (!(iss >> slot >> glyphId))
            {
                ChatHandler(player->GetSession()).SendSysMessage("用法：wob_glyph <0..5> <glyphId>");
                return true;
            }
            ApplyGlyph(player, static_cast<uint8>(slot), glyphId);
            return true;
        }

        return false;
    }

    class WobBootstrapWorldScript : public WorldScript
    {
    public:
        WobBootstrapWorldScript() : WorldScript("WobBootstrapWorldScript") {}

        void OnAfterConfigLoad(bool /*reload*/) override
        {
            // 1. 关掉全部 7 项耐久损失（全设 0 = 装备永不磨损，无需手动改 worldserver.conf）
            sWorld->setRate(RATE_DURABILITY_LOSS_ON_DEATH, 0.0f);
            sWorld->setRate(RATE_DURABILITY_LOSS_ON_SPIRIT_RESURRECT, 0.0f);
            sWorld->setRate(RATE_DURABILITY_LOSS_DAMAGE, 0.0f);
            sWorld->setRate(RATE_DURABILITY_LOSS_ABSORB, 0.0f);
            sWorld->setRate(RATE_DURABILITY_LOSS_PARRY, 0.0f);
            sWorld->setRate(RATE_DURABILITY_LOSS_BLOCK, 0.0f);
            sWorld->setBoolConfig(CONFIG_DURABILITY_LOSS_IN_PVP, false);

            // 2. 开启无限弹药（射击不扣减数量）
            sWorld->setBoolConfig(CONFIG_ENABLE_INFINITEAMMO, true);

            // 3. 关闭跨大陆载具（船/飞艇）与冬拥湖（2 = 彻底禁用冬拥湖初始化）
            sWorld->setBoolConfig(CONFIG_ENABLE_CONTINENT_TRANSPORT, false);
            sWorld->setIntConfig(CONFIG_WINTERGRASP_ENABLE, 2);

            LOG_INFO("module", "[mod-wob-bootstrap] 覆写全局配置：耐久磨损=0 (7项全部置0)，无限弹药=开，跨大陆载具=关，冬拥湖=2(彻底关闭)");
        }

        void OnStartup() override
        {
            if (!LoadConfig().enabled)
                return;
            PatchNoReagentSpellInfos();
            PatchTransformMountSpellInfos();
            PatchRuneforgeSpellInfos();
        }
    };

    bool IsHeadlessBot(Player const* player)
    {
        if (!player)
            return true;
        WorldSession const* session = player->GetSession();
        return !session || session->IsHeadless();
    }

    class WobBootstrapPlayerScript : public PlayerScript
    {
    public:
        WobBootstrapPlayerScript() : PlayerScript("WobBootstrapPlayerScript") {}

        void OnPlayerCreate(Player* player) override
        {
            if (!LoadConfig().enabled || IsHeadlessBot(player)) return;
            LOG_INFO("module", "[mod-wob-bootstrap] OnPlayerCreate {}", player->GetName());
            EnsureLevel(player, false);
            EnsureDeathKnightStartQuests(player, false);
            PrepareStartingEquipment(player);
            player->SetFullHealth();

            // The core invokes this hook after its initial save. Wait for the new
            // inventory to persist before the core acknowledges character creation.
            auto transaction = CharacterDatabase.BeginTransaction();
            player->SaveToDB(transaction, false, false);
            auto result = CharacterDatabase.AsyncCommitTransaction(transaction);
            if (!result.m_future.get())
                LOG_ERROR("module", "[mod-wob-bootstrap] Could not save starting equipment for {}", player->GetName());
        }

        void OnPlayerFirstLogin(Player* player) override
        {
            if (!LoadConfig().enabled || IsHeadlessBot(player)) return;
            LOG_INFO("module", "[mod-wob-bootstrap] first login {}", player->GetName());
            EnsureCoreBootstrap(player);
            MaintainHunterPet(player);
            TopUpSupplies(player);
            ApplyBootEnchant(player);
            EnsureNoReagent(player);
            EnsureDurabilityFull(player);
            EnsureAmmo(player);
        }

        void OnPlayerLogin(Player* player) override
        {
            if (!LoadConfig().enabled || IsHeadlessBot(player)) return;
            LOG_INFO("module", "[mod-wob-bootstrap] login {}", player->GetName());
            EnsureCoreBootstrap(player);
            MaintainHunterPet(player);
            TopUpSupplies(player);
            ApplyBootEnchant(player);
            EnsureNoReagent(player);
            EnsureDurabilityFull(player);
            EnsureAmmo(player);
        }

        void OnPlayerEquip(Player* player, Item* /*it*/, uint8 /*bag*/, uint8 slot, bool /*update*/) override
        {
            if (IsHeadlessBot(player)) return;
            if (slot == EQUIPMENT_SLOT_RANGED)
                EnsureAmmo(player);
        }

        void OnPlayerUnequip(Player* player, Item* /*it*/) override
        {
            if (IsHeadlessBot(player)) return;
            EnsureAmmo(player);
        }

        void OnPlayerLogout(Player* player) override
        {
            if (IsHeadlessBot(player)) return;
            std::lock_guard<std::mutex> lock(g_hunterPetStateMutex);
            g_hunterPetState.erase(player->GetGUID().GetCounter());
        }

        void OnPlayerUpdate(Player* player, uint32 diff) override
        {
            if (IsHeadlessBot(player)) return;

            // 兜底：防止任意光环/天赋切换触发 HandleNoReagentUseAura 把免材料掩码冲回 0，
            // 或萨满新生雕文被动意外丢失。正常情况下仅比较 3 个 u32，零发包。
            bool needReagentRestore =
                player->GetUInt32Value(PLAYER_NO_REAGENT_COST_1) != 0xFFFFFFFFu ||
                player->GetUInt32Value(PLAYER_NO_REAGENT_COST_1 + 1) != 0xFFFFFFFFu ||
                player->GetUInt32Value(PLAYER_NO_REAGENT_COST_1 + 2) != 0xFFFFFFFFu ||
                (player->getClass() == CLASS_SHAMAN && !player->HasAura(58059));
            if (needReagentRestore)
                EnsureNoReagent(player);

            if (player->getClass() != CLASS_HUNTER)
                return;

            ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
            bool needTalentClean = false;
            bool needHappinessCheck = false;
            {
                std::lock_guard<std::mutex> lock(g_hunterPetStateMutex);
                HunterPetRuntimeState& state = g_hunterPetState[guid];
                needTalentClean = !state.talentCleaned;
                state.happinessCheckTimer += diff;
                if (state.happinessCheckTimer >= 30000) // 每 30 秒轮询一次
                {
                    state.happinessCheckTimer = 0;
                    needHappinessCheck = true;
                }
            }

            // 脏天赋单次兜底：宠物加载晚于登录钩子时，登录那次清洗会扑空，
            // 这里等宠进世界后补洗一次。
            if (needTalentClean)
            {
                if (Pet* pet = player->GetPet())
                {
                    if (pet->getPetType() == HUNTER_PET)
                    {
                        CleanIllegitimatePetTalents(pet);
                        std::lock_guard<std::mutex> lock(g_hunterPetStateMutex);
                        g_hunterPetState[guid].talentCleaned = true;
                    }
                }
            }

            if (needHappinessCheck)
            {
                if (Pet* pet = player->GetPet())
                {
                    // 仅当宠物掉出 HAPPY（125% 伤害档位）时才拉回，平时 0 开销零发包
                    if (pet->getPetType() == HUNTER_PET && pet->GetHappinessState() != HAPPY)
                    {
                        pet->SetPower(POWER_HAPPINESS, pet->GetMaxPower(POWER_HAPPINESS));
                    }
                }
            }
        }

        bool OnPlayerCanUseChat(Player* player, uint32 /*type*/, uint32 /*language*/, std::string& msg) override
        {
            if (!LoadConfig().enabled || IsHeadlessBot(player)) return true;
            // 前缀不能带点：`.` 开头的消息会被 AC 内置命令系统（Chat.cpp 的
            // ParseCommands）先行消费，AllowPlayerCommands=1 或 GM 账号下
            // 未知点命令直接被吃，到不了本钩子。
            if (msg.rfind("wob_", 0) != 0) return true;
            if (msg.rfind("wob_wardrobe", 0) == 0) return true;
            HandleWobCommand(player, msg);
            return false; // 所有 wob_* 都被本模块吞掉，不广播
        }
    };

    void SendStableErr(WorldSession* session, char const* reason)
    {
        WorldPacket data(SMSG_STABLE_RESULT, 1);
        data << uint8(6); // STABLE_ERR_STABLE
        session->SendPacket(&data);
        if (reason && *reason)
            ChatHandler(session).SendSysMessage(reason);
    }

    // 野外（MAP_COMMON、非战场/竞技场/副本）脱战且无阻断状态时直接秒退回角色选择，
    // 其余场景交回核心 HandleLogoutRequestOpcode 原样处理（战斗报错或 20 秒倒计时）。
    bool HandleInstantWorldLogout(WorldSession* session)
    {
        WobBootstrapConfig const cfg = LoadConfig();
        if (!cfg.enabled || !cfg.instantWorldLogout)
            return true;

        Player* player = session->GetPlayer();
        if (!player || !player->IsInWorld())
            return true;

        // 已满足核心原生秒退条件时交回核心处理，保持日志与逻辑完全一致。
        if (session->HasPermission(rbac::RBAC_PERM_INSTANT_LOGOUT)
            || (player->HasPlayerFlag(PLAYER_FLAGS_RESTING) && !player->IsInCombat())
            || player->IsInFlight())
        {
            return true;
        }

        Map const* map = player->GetMap();
        if (!map || !map->IsWorldMap() || player->InBattleground())
            return true;

        AreaTableEntry const* area = sAreaTableStore.LookupEntry(player->GetAreaId());
        bool const preventAfkSanctuaryLogout = sWorld->getIntConfig(CONFIG_AFK_PREVENT_LOGOUT) == 1
            && player->isAFK() && area && area->IsSanctuary();
        bool const preventAfkLogout = (sWorld->getIntConfig(CONFIG_AFK_PREVENT_LOGOUT) == 2
            || session->HasAccountFlag(ACCOUNT_FLAG_NOKICK)) && player->isAFK();

        if (player->IsInCombat()
            || player->m_movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR)
            || preventAfkSanctuaryLogout
            || preventAfkLogout
            || player->duel
            || player->HasAura(9454))
        {
            return true;
        }

        if (ObjectGuid lguid = player->GetLootGUID())
            session->DoLootRelease(lguid);

        WorldPackets::Character::LogoutResponse logoutResponse;
        logoutResponse.LogoutResult = 0;
        logoutResponse.Instant = true;
        session->SendPacket(logoutResponse.Write());

        session->LogoutPlayer(true);
        return false;
    }

    class WobBootstrapServerScript : public ServerScript
    {
    public:
        WobBootstrapServerScript()
            : ServerScript("WobBootstrapServerScript", { SERVERHOOK_CAN_PACKET_RECEIVE }) {}

        bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
        {
            if (!session || session->IsHeadless())
                return true;

            uint16 const opcode = packet.GetOpcode();
            if (opcode == CMSG_LOGOUT_REQUEST)
                return HandleInstantWorldLogout(session);

            if (opcode != CMSG_STABLE_PET &&
                opcode != CMSG_UNSTABLE_PET &&
                opcode != CMSG_STABLE_SWAP_PET)
            {
                return true;
            }

            if (!LoadConfig().enabled)
                return true;

            Player* player = session->GetPlayer();
            if (!player || !player->IsInWorld())
                return true;

            if (!player->IsAlive())
            {
                SendStableErr(session, "死亡状态下无法操作兽栏。");
                return false;
            }

            if (player->IsInCombat())
            {
                SendStableErr(session, "战斗中无法操作兽栏。");
                return false;
            }

            if (player->getClass() == CLASS_HUNTER)
            {
                if (!player->GetPet() && player->GetTemporaryUnsummonedPetNumber())
                    player->ResummonPetTemporaryUnSummonedIfAny();

                if (PetStable* st = player->GetPetStable())
                {
                    if (!player->GetPet() && st->CurrentPet)
                    {
                        SendStableErr(session, "当前宠物处于临时收起状态（骑乘/载具/飞行中），请先解除后再操作兽栏。");
                        return false;
                    }

                    if (!player->GetPet() &&
                        st->UnslottedPets.size() == 1 &&
                        st->UnslottedPets[0].Type == HUNTER_PET &&
                        st->UnslottedPets[0].Health == 0)
                    {
                        SendStableErr(session, "未召唤的宠物处于死亡状态，请先施放【复活宠物】后再操作兽栏。");
                        return false;
                    }

                    if ((opcode == CMSG_UNSTABLE_PET || opcode == CMSG_STABLE_SWAP_PET) &&
                        !player->GetPet() &&
                        !st->CurrentPet &&
                        st->UnslottedPets.size() > 1)
                    {
                        SendStableErr(session, "兽栏已满且有多只未归栏宠物，请先腾出空位或放生多余宠物。");
                        return false;
                    }
                }

                // 取出/交换宠物后，下一次 OnPlayerUpdate 重新检查新宠的脏天赋。
                if (opcode == CMSG_UNSTABLE_PET || opcode == CMSG_STABLE_SWAP_PET)
                {
                    std::lock_guard<std::mutex> lock(g_hunterPetStateMutex);
                    if (auto itr = g_hunterPetState.find(player->GetGUID().GetCounter()); itr != g_hunterPetState.end())
                        itr->second.talentCleaned = false;
                }
            }

            return true;
        }
    };

    class WobBootstrapDatabaseScript : public DatabaseScript
    {
    public:
        WobBootstrapDatabaseScript() : DatabaseScript("WobBootstrapDatabaseScript") {}

        bool OnModuleDatabasesLoading() override
        {
            CharacterDatabase.DirectExecute(
                "CREATE TABLE IF NOT EXISTS mod_wob_bootstrap_done ("
                "guid int unsigned NOT NULL PRIMARY KEY, "
                "version int unsigned NOT NULL DEFAULT 0, "
                "updated_at timestamp NOT NULL DEFAULT CURRENT_TIMESTAMP "
                "ON UPDATE CURRENT_TIMESTAMP) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");

            // 此时 world DB 已经 open；如果 mod_wob_glyph.sql 还没执行，
            // 这里会返回 null 并打印 warning，职业校验暂时禁用。
            LoadGlyphClassMask();
            return true;
        }
    };
}

void AddSC_mod_wob_bootstrap()
{
    new WobBootstrapWorldScript();
    new WobBootstrapDatabaseScript();
    new WobBootstrapPlayerScript();
    new WobBootstrapServerScript();
}
