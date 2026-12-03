# mod-temucraft-issues

The server half of the Temucraft **Issue Reporter**, a retail-style bug and feedback reporter built on the way
Blizzard's own 3.3.5 PTR addon [FeedbackUI](https://github.com/wowgaming/FeedbackUI) sends its reports. The client
half is `TemucraftIssues.lua` in mod-temucraft-client-version (FrameXML, so no addon to install, enable or taint).

## What players get

- An **Issue Reporter** button (bug icon, "i" badge) above the action bars, bottom centre. Shift-drag moves it (saved
  per account). A click opens a menu: **Zone Bug**, **General Bug**, **Feedback / Suggestion**. `/issue` opens it too.
- **"Press F6 to submit an issue for this Spell"** (Item, Quest, Creature) at the bottom of tooltips, and on quest log
  titles, quest tracker lines and world map quest POIs. The key opens a dialog for exactly that spell, item, quest or
  creature; without a tooltip it opens a general bug report. F6 is bound by default when it is free; `/issuekey
  SHIFT-F6` binds another key, `/issuekey none` unbinds it (it is a click binding: FrameXML can't add an entry to the
  Key Bindings window without replacing the client's own `Bindings.xml`).
- After Submit: **"Thanks! Report #123 sent."** once the server has stored it.

The button, the hint lines and the key only work while the server says reporting is on: **always on the PTR**
(`Temucraft.PTR.Enable = 1`), and on Live when `Temucraft.Issues.Enable = 1`.

## How a report is stored

The client sends `ReportBug(json)` (or `ReportSuggestion(json)` for feedback), the stock 3.3.5 call (CMSG_BUG). The
client adds its own system block to that packet (checked in the 3.3.5 client, `SendBugOpcode`): the stock `bugreport`
row gets that block as `content` and the JSON as `type`, the same as FeedbackUI rows, so
[Kitzunu's dashboard](https://github.com/Kitzunu/Dashboard) reads them.

This module takes CMSG_BUG over with `ServerScript::CanPacketReceive` (no core change; CMSG_BUG is a world-thread
opcode, so the player is safe to read there). It

- adds what only the server knows to the JSON, as more `"key" : "value"` pairs: `serverAccountId`, `serverRealmId`,
  `serverRealmType` (PTR / Live), `serverCharacterGuid`, `serverCharacterName`, `serverMap`, `serverInstanceId`,
  `serverZoneId`, `serverAreaId`, `serverPosition` (`x y z, o`), `serverTargetGuid` / `serverTargetEntry` (when a
  unit is targeted), `serverCoreRevision` and `serverTime`. They come last, so with MySQL's JSON functions they win
  over anything a client sent under the same names;
- rate limits per account (`RateLimit.Count` reports in `RateLimit.Seconds`; GMs are not limited);
- stores the row with a known id and answers the client `ACK~<id>`, or `RATE~<seconds>`;
- keeps a status per report in `mod_temucraft_issue_status` (characters DB, keyed by `bugreport.id`; the stock table is
  not altered). `.temucraft issues close` also sets `bugreport.State` to 0, which the dashboard's Open / Closed tabs use.
- A report that isn't JSON (another client) is wrapped into a FeedbackUI-style object around its text; an empty
  `content` is filled with the same lines the client writes (Realm, Character, Map, Zone, Position, Target, Auras).

When reporting is off, CMSG_BUG goes to the core's own handler as before.

A row (`type`, shortened, and `content`):

```
{"addonTitle" : "Temucraft Issue Reporter","addonVersion" : "1.5.0","build" : "12340","category" : "spell",
 "character" : "Lvl 80 Human Female Paladin","coords" : "42, 29","feedbacktype" : "0","locale" : "enUS",
 "map" : "Eastern Kingdoms","name" : "Ryan","objectname" : "Holy Shock","realm" : "Temucraft PTR",
 "reportDate" : "11 25 2026 20:14:05","reportSubjectId" : "48825","reportSubjectType" : "Spells",
 "temucraftClientVersion" : "1.5.0","text" : "Heals for 0 on my target","version" : "3.3.5","zone" : "Stormwind City",
 ... ,"serverAccountId" : "5","serverRealmId" : "2","serverRealmType" : "PTR","serverCharacterGuid" : "17",
 "serverCharacterName" : "Ryan","serverMap" : "0","serverInstanceId" : "0","serverZoneId" : "1519",
 "serverAreaId" : "5148","serverPosition" : "-8833.380 628.620 94.010, 1.060","serverCoreRevision" : "7ffa9e215a1b",
 "serverTime" : "11 25 2026 20:14:05"}
```

```
Username:	ryan
Computer:	RYAN-PC
Processors:	16
Processor vendor:	AMD
Processor speed:	  3.80GHz
Memory:	32704MB
OS:		Windows 7 x64 ...
Version:	WoW [Release] Build 12340 (Jun 24 2010 23:54:57)
Realm:	Temucraft PTR
Account:	RYAN
Character:	Ryan (level 80 Human Female Paladin)
Map:		0 (Azeroth)
Zone:		Stormwind City - Trade District
Position:	-8833.379883 628.619995 94.010002, 1.060000
Target:	Stormwind City Guard
Auras:
	Blessing of Kings(20217)
	Devotion Aura(48942)
```

## Install

1. Put this folder in `modules/` of your AzerothCore source, re-run CMake and build (the loader is
   `src/mod_temucraft_issues_loader.cpp`).
2. The SQL in `data/sql/` is applied by the worldserver on its next start and is safe to run again:
   `mod_temucraft_issue_status` (characters, `CREATE TABLE IF NOT EXISTS`) and the RBAC permissions (auth: only this
   module's own rows 104201-104249 and their links are replaced).
3. Copy `conf/mod-temucraft-issues.conf.dist` to `configs/modules/mod-temucraft-issues.conf`; on Live set
   `Temucraft.Issues.Enable = 1` to turn reporting on (the PTR reads `Temucraft.PTR.Enable` from mod-temucraft-ptr's
   config). Needs the Temucraft client 1.6.0 or later for the button and the hints.

## Addon messages (prefix `TIR`)

Whispered to oneself (`AddonChannel = 1`, the default). The client sends `HELLO` (after login); the server answers
`STATE~<on 0/1>~<button 0/1>` (also sent at login). After each CMSG_BUG it answers `ACK~<report id>`,
`RATE~<seconds to wait>` or `ERR` (unreadable packet, or a JSON over 8000 bytes). `OFF` is understood by the client
but not sent: with reporting off the report goes to the core's own handler and gets no answer.

## GM commands

| Command | Permission | What |
|---|---|---|
| `.temucraft issues list [n] [all]` | 104201 | the newest n (10, at most 50) open reports; `all` also closed ones |
| `.temucraft issues show <id>` | 104202 | one report: subject, sender, place, client and core versions, text |
| `.temucraft issues close <id> [note]` | 104203 | closes it (and sets `bugreport.State` = 0) |
| `.temucraft issues open <id>` | 104204 | opens it again |

They are linked to the administrator roles 192 and 1014 (`data/sql/db-auth/base/mod_temucraft_issues_rbac.sql`,
range 104201-104249; no role row is changed). Give one to a GM with `.rbac account grant <account> <id>`.

## Settings (`conf/mod-temucraft-issues.conf.dist`)

| Setting | Default | What |
|---|---|---|
| `Temucraft.Issues.Enable` | 0 | reporting on Live (the PTR is always on) |
| `Temucraft.Issues.ShowButton` | 1 | show the button while reporting is on (0: only the key and `/issue`) |
| `Temucraft.Issues.RateLimit.Count` / `.Seconds` | 5 / 600 | reports per account per window; 0 = no limit |
| `Temucraft.Issues.Discord` | 0 | post each report on Discord |
| `Temucraft.Issues.Discord.Source` | issues | the event source name the bot maps to a channel |

**Discord:** mod-chat-transmitter reads `chat_transmitter_event_queue` (characters DB) and posts each row; this module
inserts "Report #12 (Bug, Spells: Holy Shock) by Ryan in Stormwind City: ..." there with the source `issues`. The bot
picks the channel with `channels.default.notifications.issues` in its `config.json` (or its default channel). Without
mod-chat-transmitter's table nothing is posted (a warning at startup when the setting is on).

## Limits

- The whole CMSG_BUG must stay under 10240 bytes or the core drops the connection; the client keeps the JSON under
  5000 bytes (it drops the addon lists, equipment and talents first, then shortens the text) and the server refuses a
  JSON over 8000.
- Reports are stored with an explicit id, counted on in memory from `MAX(id)` (read at startup and when `.reload config`
  turns reporting on). The insert is an asynchronous transaction (the report and its status row), so the world thread
  never waits on it. Anything else inserting into `bugreport` while reporting is on could collide (that insert would
  fail and show in the DB error log); nothing in Temucraft does.
- The JSON is read with a small `"key" : "value"` reader for the GM commands; values must be strings (FeedbackUI writes
  every value as one).
