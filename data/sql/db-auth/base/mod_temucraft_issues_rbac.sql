-- mod-temucraft-issues: its commands (under .temucraft issues) as RBAC permissions 104201-104249, admin only by
-- default (linked to the administrator roles 192 and 1014). Only this module's own permission rows and their links
-- are replaced; no role row is touched. Give one to a GM account with .rbac account grant <account> <id>.
DELETE FROM `rbac_linked_permissions` WHERE `linkedId` BETWEEN 104201 AND 104249;
DELETE FROM `rbac_permissions` WHERE `id` BETWEEN 104201 AND 104249;
INSERT INTO `rbac_permissions` (`id`, `name`) VALUES
(104201, 'Command: temucraft issues list'),
(104202, 'Command: temucraft issues show'),
(104203, 'Command: temucraft issues close'),
(104204, 'Command: temucraft issues open');
INSERT INTO `rbac_linked_permissions` (`id`, `linkedId`) VALUES
(192, 104201),
(1014, 104201),
(192, 104202),
(1014, 104202),
(192, 104203),
(1014, 104203),
(192, 104204),
(1014, 104204);
