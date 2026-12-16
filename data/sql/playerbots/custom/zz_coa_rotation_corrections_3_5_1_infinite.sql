-- Temporal Swiftness and Temporal Restoration replace each other in spell group 1155.
-- Keep the normal Shard cast at 88 for characters without Anomaly Spikes.
DELETE FROM `playerbots_custom_strategy`
WHERE `owner` = 0 AND `name` = 'chronomancer-infinite'
  AND `action_line` IN (
    'buff missing::Temporal Swiftness>cast buff::Temporal Swiftness!28',
    'can cast::Chromatic Shard>cast::Chromatic Shard!6',
    'buff missing::Incarnation of Chaos>cast buff::Incarnation of Chaos!87',
    'target has aura::Past Mistakes>cast buff::Incarnation of Chaos!87'
  );

INSERT INTO `playerbots_custom_strategy` (`name`, `idx`, `owner`, `action_line`)
SELECT 'chronomancer-infinite', `r`.`idx`, 0, `r`.`action_line`
FROM (
  SELECT 9 AS `idx`, 'boss has my aura::Past Mistakes>cast buff::Incarnation of Chaos!87' AS `action_line`
  UNION ALL SELECT 10, 'buff missing::Temporal Restoration>cast buff::Temporal Restoration!97'
  UNION ALL SELECT 29, 'aura stacks::Chromatic Shard,8>cast::Chromatic Shard!96'
  UNION ALL SELECT 32, 'has aura::Incarnation of Chaos>cast::Chromatic Shard!97'
) AS `r`
LEFT JOIN `playerbots_custom_strategy` AS `s`
  ON `s`.`name` = 'chronomancer-infinite' AND `s`.`owner` = 0 AND `s`.`action_line` = `r`.`action_line`
WHERE `s`.`id` IS NULL
  AND EXISTS (
    SELECT 1 FROM `playerbots_custom_strategy` WHERE `owner` = 0 AND `name` = 'chronomancer-infinite'
  );
