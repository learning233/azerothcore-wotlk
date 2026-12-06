-- Fix Alterac Valley tower/bunker bowmen (Stormpike Bowman 13358 & Frostwolf Bowman 13359):
-- 1. Strip SMART_EVENT_FLAG_DIFFICULTY_0 (0x002 / Normal Dungeon) from all SmartAI events.
--    Alterac Valley is MAP_BATTLEGROUND (IsDungeon() == false), so SmartScript::FillScript()
--    previously skipped every single event for both bowmen.
-- 2. Clear the unreachable event_phase_mask = 1 on Stormpike Bowman (13358) id = 3
--    (SMART_EVENT_RANGE 5-80yd Shoot 22121), matching Frostwolf Bowman (13359), and set
--    min range to 5yd so close-range targets fall through to melee instead of dead-zoning.
-- 3. Clear SMART_EVENT_FLAG_NOT_REPEATABLE (0x001) on id = 2 (On Aggro -> Shoot) and
--    id = 5 (On Evade -> Set Sheath Melee), and link id = 2 -> id = 4 (Set Sheath Ranged)
--    so bowmen fire immediately on every aggro with their bow drawn.
-- 4. Enable melee auto-attack on id = 1 (action_param1 = 1) and add id = 8 (0-5yd -> Set
--    Sheath Melee) so bowmen swing melee when a player closes into melee range (5yd), while
--    staying stationary (id = 0) and shooting from 5-80yd.
-- 5. Raise detection_range to 45 (MAX_AGGRO_RADIUS) across all 4 AV level brackets and set
--    m_CombatDistance = 25 via id = 7 (SMART_ACTION_SET_COMBAT_DISTANCE = 205) so tower/bunker
--    bowmen pass Creature::CanStartAttack()'s Z-height check (3 + 25 = 28yd) and aggro
--    players standing or running on the ground below the tower.
-- 6. Add id = 6 (SMART_EVENT_RANGE 80-500yd -> SMART_ACTION_EVADE) so stationary bowmen drop
--    combat within 1s once the target leaves their 80yd shooting range instead of holding
--    players in combat up to Visibility.Distance.BGArenas (250yd).

UPDATE `smart_scripts`
SET `event_flags` = `event_flags` & ~2
WHERE `entryorguid` IN (13358, 13359)
  AND `source_type` = 0
  AND (`event_flags` & 2) <> 0;

UPDATE `smart_scripts`
SET `event_flags` = `event_flags` & ~1
WHERE `entryorguid` IN (13358, 13359)
  AND `source_type` = 0
  AND `id` IN (2, 5)
  AND (`event_flags` & 1) <> 0;

UPDATE `smart_scripts`
SET `link` = 4
WHERE `entryorguid` IN (13358, 13359)
  AND `source_type` = 0
  AND `id` = 2;

UPDATE `smart_scripts`
SET `event_phase_mask` = 0,
    `event_param5` = 5
WHERE `entryorguid` IN (13358, 13359)
  AND `source_type` = 0
  AND `id` = 3;

UPDATE `smart_scripts`
SET `link` = 7,
    `action_param1` = 1
WHERE `entryorguid` IN (13358, 13359)
  AND `source_type` = 0
  AND `id` = 1;

DELETE FROM `smart_scripts`
WHERE `entryorguid` IN (13358, 13359)
  AND `source_type` = 0
  AND `id` IN (6, 7, 8);

INSERT INTO `smart_scripts` (`entryorguid`, `source_type`, `id`, `link`, `event_type`, `event_phase_mask`, `event_chance`, `event_flags`, `event_param1`, `event_param2`, `event_param3`, `event_param4`, `event_param5`, `event_param6`, `action_type`, `action_param1`, `action_param2`, `action_param3`, `action_param4`, `action_param5`, `action_param6`, `target_type`, `target_param1`, `target_param2`, `target_param3`, `target_param4`, `target_x`, `target_y`, `target_z`, `target_o`, `comment`) VALUES
(13358, 0, 6, 0, 9, 0, 100, 0, 0, 0, 1000, 1000, 80, 500, 24, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 'Stormpike Bowman - Out of 80yd Range - Evade'),
(13358, 0, 7, 0, 61, 0, 100, 512, 0, 0, 0, 0, 0, 0, 205, 25, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 'Stormpike Bowman - Out of Combat - Set Combat Distance 25 (Z-height aggro)'),
(13358, 0, 8, 0, 9, 0, 100, 0, 0, 0, 1000, 1000, 0, 5, 40, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 'Stormpike Bowman - Within 0-5yd Range - Set Sheath Melee'),
(13359, 0, 6, 0, 9, 0, 100, 0, 0, 0, 1000, 1000, 80, 500, 24, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 'Frostwolf Bowman - Out of 80yd Range - Evade'),
(13359, 0, 7, 0, 61, 0, 100, 512, 0, 0, 0, 0, 0, 0, 205, 25, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 'Frostwolf Bowman - Out of Combat - Set Combat Distance 25 (Z-height aggro)'),
(13359, 0, 8, 0, 9, 0, 100, 0, 0, 0, 1000, 1000, 0, 5, 40, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 'Frostwolf Bowman - Within 0-5yd Range - Set Sheath Melee');

UPDATE `creature_template`
SET `detection_range` = 45
WHERE `entry` IN (13358, 22766, 32089, 37410, 13359, 22739, 31978, 37297);
