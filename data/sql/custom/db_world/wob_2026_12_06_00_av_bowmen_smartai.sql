-- Fix Alterac Valley tower/bunker bowmen (Stormpike Bowman 13358 & Frostwolf Bowman 13359):
-- 1. Strip SMART_EVENT_FLAG_DIFFICULTY_0 (0x002 / Normal Dungeon) from all SmartAI events.
--    Alterac Valley is MAP_BATTLEGROUND (IsDungeon() == false), so SmartScript::FillScript()
--    previously skipped every single event for both bowmen.
-- 2. Clear the unreachable event_phase_mask = 1 on Stormpike Bowman (13358) id = 3
--    (SMART_EVENT_RANGE 0-80yd Shoot 22121), matching Frostwolf Bowman (13359).
-- 3. Raise detection_range to 45 (MAX_AGGRO_RADIUS) across all 4 AV level brackets so
--    archers on bunkers/towers aggro and shoot enemies passing nearby on the road.

UPDATE `smart_scripts`
SET `event_flags` = `event_flags` & ~2
WHERE `entryorguid` IN (13358, 13359)
  AND `source_type` = 0
  AND (`event_flags` & 2) <> 0;

UPDATE `smart_scripts`
SET `event_phase_mask` = 0
WHERE `entryorguid` = 13358
  AND `source_type` = 0
  AND `id` = 3;

UPDATE `creature_template`
SET `detection_range` = 45
WHERE `entry` IN (13358, 22766, 32089, 37410, 13359, 22739, 31978, 37297);
