-- Strip SMART_EVENT_FLAG_DIFFICULTY_0 (0x002 / Normal Dungeon) from the remaining
-- 20 Alterac Valley NPCs (75 SmartAI rows) whose scripts were skipped by
-- SmartScript::FillScript() because Alterac Valley is MAP_BATTLEGROUND
-- (IsDungeon() == false).

UPDATE `smart_scripts`
SET `event_flags` = `event_flags` & ~2
WHERE `entryorguid` IN (
    11600, -- Irondeep Shaman
    11604, -- Whitewhisker Geomancer
    11657, -- Morloch
    11675, -- Snowblind Windcaller
    11677, -- Taskmaster Snivvle
    13078, -- Umi Thorson
    13079, -- Keetar
    13080, -- Irondeep Guard
    13081, -- Irondeep Raider
    13086, -- Aggi Rumblestomp
    13087, -- Coldmine Invader
    13096, -- Coldmine Explorer
    13098, -- Irondeep Surveyor
    13099, -- Irondeep Explorer
    13236, -- Primalist Thurloga
    13317, -- Coldmine Miner
    13331, -- Veteran Defender
    13332, -- Veteran Guardian
    13396, -- Irondeep Miner
    13397  -- Irondeep Peon
)
  AND `source_type` = 0
  AND (`event_flags` & 2) <> 0;
