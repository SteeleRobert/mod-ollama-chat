-- Episodic memory for bots: a continuous log of events that matter to the character,
-- plus rolling LLM-written biography chapters layered on top of it.
--
-- `event_type` is deliberately a free VARCHAR and `detail` a free JSON object: adding a
-- new kind of memory requires no schema change, only a new RecordBotEvent() call site.

CREATE TABLE IF NOT EXISTS `mod_ollama_chat_bot_events` (
    `id`            BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
    `bot_guid`      BIGINT UNSIGNED NOT NULL,
    `timestamp`     DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
    `event_type`    VARCHAR(32) NOT NULL COMMENT 'Free-form: killed, died, leveled_up, quest_done, duel_won, ...',
    `actor_guid`    BIGINT UNSIGNED NULL COMMENT 'The other party (killer, duellist, group mate) when there is one',
    `actor_name`    VARCHAR(48) NULL COMMENT 'Denormalized so names survive deletes and renames',
    `map`           SMALLINT UNSIGNED NULL,
    `zone`          INT UNSIGNED NULL,
    `area`          INT UNSIGNED NULL,
    `x`             FLOAT NULL,
    `y`             FLOAT NULL,
    `z`             FLOAT NULL,
    `bot_level`     TINYINT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'Level at event time; anchors biography chronology',
    `count`         INT UNSIGNED NOT NULL DEFAULT 1 COMMENT 'Coalescing counter: repeats collapse into one row',
    `coalesce_key`  VARCHAR(96) NULL COMMENT 'Identity a repeat must match to coalesce; NULL means never coalesce',
    `detail`        JSON NULL COMMENT 'Type-specific payload; rendered generically for unknown types',
    `summarized`    TINYINT(1) NOT NULL DEFAULT 0,
    PRIMARY KEY (`id`),
    KEY `idx_bot_time` (`bot_guid`, `timestamp`),
    KEY `idx_bot_unsum` (`bot_guid`, `summarized`, `timestamp`),
    KEY `idx_bot_actor` (`bot_guid`, `actor_guid`),
    KEY `idx_bot_coalesce` (`bot_guid`, `event_type`, `coalesce_key`, `timestamp`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS `mod_ollama_chat_bot_biography` (
    `id`              BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
    `bot_guid`        BIGINT UNSIGNED NOT NULL,
    `created_at`      DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
    `period_start`    DATETIME NOT NULL,
    `period_end`      DATETIME NOT NULL,
    `level_start`     TINYINT UNSIGNED NOT NULL DEFAULT 0,
    `level_end`       TINYINT UNSIGNED NOT NULL DEFAULT 0,
    `chapter`         TEXT NOT NULL COMMENT 'LLM prose, a few sentences',
    `events_consumed` INT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'Provenance: how many event rows fed this chapter',
    PRIMARY KEY (`id`),
    KEY `idx_bot_period` (`bot_guid`, `period_end`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

-- Every summariser call, whether it worked or not: the prompt that went out, the raw
-- reply that came back, what was parsed out of it, and whether that parse was the shape
-- the prompt asked for.
--
-- This exists because a schema in Ollama's `format` parameter is silently ignored on this
-- stack - the model answers with markdown prose and the chapter quietly becomes garbage.
-- Without the raw reply in a table, that failure is invisible. With it, `SELECT * FROM
-- mod_ollama_chat_bot_memory_llm_log WHERE parsed_ok = 0` is the whole diagnosis.
-- (Same idea as mod_ollama_bot_buddy_journal.)

CREATE TABLE IF NOT EXISTS `mod_ollama_chat_bot_memory_llm_log` (
    `id`             BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
    `bot_guid`       BIGINT UNSIGNED NOT NULL,
    `created_at`     DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
    `kind`           VARCHAR(32) NOT NULL COMMENT 'summarize, compact, ...',
    `model`          VARCHAR(128) NULL,
    `latency_ms`     INT UNSIGNED NOT NULL DEFAULT 0,
    `items_consumed` INT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'events for summarize, chapters for compact',
    `parsed_ok`      TINYINT(1) NOT NULL DEFAULT 0 COMMENT '1 = reply really was {"chapter": "..."}',
    `prompt`         MEDIUMTEXT NULL,
    `raw_reply`      MEDIUMTEXT NULL COMMENT 'exactly what the model returned, unprocessed',
    `parsed_text`    TEXT NULL COMMENT 'what was used as the chapter, salvaged or otherwise',
    PRIMARY KEY (`id`),
    KEY `idx_bot_created` (`bot_guid`, `created_at`),
    KEY `idx_parsed_ok` (`parsed_ok`, `created_at`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;
