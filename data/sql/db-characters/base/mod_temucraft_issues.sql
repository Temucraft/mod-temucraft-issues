-- mod-temucraft-issues: a status per report, keyed by bugreport.id. The stock bugreport table is not changed
-- (Kitzunu's dashboard reads its State / Assignee / Comment columns; .temucraft issues close also sets State).
CREATE TABLE IF NOT EXISTS `mod_temucraft_issue_status` (
  `report_id` INT UNSIGNED NOT NULL COMMENT 'bugreport.id',
  `account` INT UNSIGNED NOT NULL DEFAULT 0,
  `guid` INT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'characters.guid of the sender',
  `realm` INT UNSIGNED NOT NULL DEFAULT 0,
  `category` VARCHAR(16) NOT NULL DEFAULT '' COMMENT 'zone, general, feedback, spell, item, quest, creature',
  `status` TINYINT UNSIGNED NOT NULL DEFAULT 1 COMMENT '1 open, 0 closed',
  `created_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  `closed_by` VARCHAR(32) DEFAULT NULL,
  `closed_at` DATETIME DEFAULT NULL,
  `note` TEXT DEFAULT NULL,
  PRIMARY KEY (`report_id`),
  KEY `idx_account` (`account`, `created_at`),
  KEY `idx_status` (`status`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci COMMENT='Temucraft Issue Reporter: report status';
