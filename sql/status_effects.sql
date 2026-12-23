-- Generated from data/status_effects.yaml by tools/codegen/build_status_effect_tables.py. Do not edit.
DROP TABLE IF EXISTS `status_effects`;
CREATE TABLE IF NOT EXISTS `status_effects` (
  `id` int(10) unsigned NOT NULL,
  `name` varchar(128) NOT NULL,
  `flags` int(10) unsigned NOT NULL DEFAULT 10,
  `overwrite` tinyint(3) unsigned NOT NULL DEFAULT 1,
  `tick_ms` int(10) unsigned NOT NULL DEFAULT 3000,
  `hidden` tinyint(4) NOT NULL DEFAULT 0,
  `silent_on_gain` tinyint(4) NOT NULL DEFAULT 0,
  `silent_on_loss` tinyint(4) NOT NULL DEFAULT 0,
  `status_gain_text_id` smallint(6) NOT NULL DEFAULT 30328,
  `status_loss_text_id` int(11) NOT NULL DEFAULT 30331,
  PRIMARY KEY (`id`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_general_ci;

INSERT INTO `status_effects` VALUES (223001, 'quick', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223002, 'haste', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223003, 'slow', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223004, 'petrification', 264241173, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223005, 'paralysis', 21, 2, 3000, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223006, 'silence', 4194325, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223007, 'blind', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223008, 'mute', 4194325, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223009, 'slowcast', 517, 1, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223010, 'glare', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223011, 'poison', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223012, 'transfixion', 268435477, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223013, 'pacification', 8388629, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223014, 'amnesia', 16777237, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223015, 'stun', 264241173, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223016, 'daze', 264241173, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223029, 'hp_boost', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223030, 'hp_penalty', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223038, 'defense_down', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223058, 'aegis_boon', 528409, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223062, 'sentinel', 1048601, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223063, 'cover', 16665, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223064, 'rampart', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223068, 'tempered_will', 265, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223073, 'taunted', 21, 2, 500, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223075, 'featherfoot', 131097, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223078, 'enduring_march', 265, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223081, 'bloodbath', 1048601, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223083, 'foresight', 262169, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223091, 'keen_flurry', 1033, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223094, 'invigorate', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223097, 'collusion', 1048601, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223104, 'quelling_strike', 1041, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223106, 'hawks_eye', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223108, 'decoy', 4113, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223116, 'presence_of_mind', 2825, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223127, 'bloodletter', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223129, 'protect', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223133, 'stoneskin', 16393, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223134, 'scourge', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223148, 'burn', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223149, 'frost', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223150, 'shock', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223160, 'berserk', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223173, 'covered', 4105, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223175, 'expert_mining', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223176, 'expert_logging', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223177, 'expert_harvesting', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223178, 'expert_fishing', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223179, 'expert_spearfishing', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223180, 'regen', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223181, 'refresh', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223182, 'regain', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223183, 'tp_bleed', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223193, 'comradery', 9, 2, 0, 0, 0, 0, 30330, 30331);
INSERT INTO `status_effects` VALUES (223194, 'strength_in_numbers', 9, 2, 0, 0, 0, 0, 30330, 30331);
INSERT INTO `status_effects` VALUES (223198, 'crafters_grace', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223199, 'gatherers_grace', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223201, 'stealth', 536871323, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223202, 'stealth_ii', 536871323, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223203, 'stealth_iii', 536871323, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223204, 'stealth_iv', 536871323, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223205, 'combo', 21, 2, 0, 0, 1, 0, 0, 30331);
INSERT INTO `status_effects` VALUES (223206, 'goring_blade', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223207, 'berserk2', 537936145, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223208, 'rampage2', 538984721, 1, 5000, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223209, 'fists_of_fire', 536872209, 2, 3000, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223210, 'fists_of_earth', 536872209, 2, 3000, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223211, 'fists_of_wind', 536872209, 2, 3000, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223212, 'power_surge_I', 1297, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223213, 'power_surge_II', 1297, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223214, 'power_surge_III', 1297, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223215, 'life_surge_I', 1048857, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223216, 'life_surge_II', 1048857, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223217, 'life_surge_III', 1048857, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223218, 'dread_spike', 16649, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223219, 'blood_for_blood', 8465, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223220, 'barrage', 3337, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223221, 'raging_strike2', 537985297, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223224, 'swiftsong', 137, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223227, 'cleric_stance', 8465, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223228, 'blissful_mind', 536871185, 1, 1000, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223229, 'dark_seal2', 1033, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223230, 'resonance2', 2569, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223231, 'excruciate', 2098185, 2, 3000, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223232, 'necrogenesis', 1048585, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223233, 'parsimony', 1049097, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223234, 'sanguine_rite2', 16393, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223235, 'aero', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223236, 'outmaneuver2', 524313, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223237, 'blindside2', 8209, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223238, 'decoy2', 4113, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223239, 'protect2', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223240, 'sanguine_rite3', 16393, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223241, 'bloodletter2', 21, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223242, 'fully_blissful_mind', 536871185, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223243, 'magic_evasion_down', 9, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (223244, 'hundred_fists', 1, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223245, 'spinning_heel', 265, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223248, 'divine_veil', 37145, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223250, 'vengeance', 16657, 1, 5000, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223251, 'antagonize', 1048857, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223252, 'mighty_strikes', 8465, 1, 3000, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223253, 'battle_voice', 265, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223254, 'ballad_of_magi', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223255, 'paeon_of_war', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223256, 'minuet_of_rigor', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223264, 'divine_regen', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223992, 'sanction', 1, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223998, 'medicated', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (223999, 'well_fed', 9, 2, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (228001, 'sleep', 264273941, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (228011, 'bind', 67108885, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (228021, 'heavy', 21, 2, 0, 0, 0, 0, 30335, 30338);
INSERT INTO `status_effects` VALUES (230001, 'synthesis_support', 0, 1, 0, 0, 0, 0, 30328, 30331);
INSERT INTO `status_effects` VALUES (230100, 'gathering_success', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230101, 'gathering_yield', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230102, 'gathering_quality', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230103, 'gathering_attempt', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230104, 'gathering_ward', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230105, 'gathering_sense', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230106, 'gathering_search', 536870921, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230107, 'gathering_truth', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230108, 'gathering_eluder', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230109, 'gathering_favor', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230110, 'gathering_resolve', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230111, 'gathering_experience', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230112, 'gathering_remainder', 9, 2, 0, 1, 1, 1, 30328, 30331);
INSERT INTO `status_effects` VALUES (230113, 'fingerprints_of_the_gods', 9, 2, 0, 1, 1, 1, 30328, 30331);
