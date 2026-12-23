-- Generated from data/zones/*/zone.yaml by python -m tools.codegen. Do not edit.
DROP TABLE IF EXISTS `zones`;
CREATE TABLE IF NOT EXISTS `zones` (
  `id` int(10) unsigned NOT NULL,
  `region_id` smallint(6) unsigned NOT NULL,
  `zone_name` varchar(255) DEFAULT NULL,
  `place_name` varchar(255) NOT NULL,
  `server_ip` varchar(32) NOT NULL,
  `server_port` int(10) unsigned NOT NULL,
  `class_path` varchar(255) NOT NULL,
  `day_music` smallint(6) unsigned NOT NULL DEFAULT 0,
  `night_music` smallint(6) unsigned NOT NULL DEFAULT 0,
  `battle_music` smallint(6) unsigned NOT NULL DEFAULT 0,
  `is_isolated` tinyint(1) unsigned NOT NULL DEFAULT 0,
  `is_inn` tinyint(1) unsigned NOT NULL DEFAULT 0,
  `can_ride_chocobo` tinyint(1) unsigned NOT NULL DEFAULT 1,
  `can_stealth` tinyint(1) unsigned NOT NULL DEFAULT 0,
  `is_instance_raid` tinyint(1) unsigned NOT NULL DEFAULT 0,
  `load_nav_mesh` tinyint(1) NOT NULL,
  PRIMARY KEY (`id`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_general_ci;

INSERT INTO zones VALUES (0, 0, NULL, '[@1F]', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (128, 101, 'sea0Field01', 'Lower La Noscea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 53, 53, 21, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (129, 101, 'sea0Field02', 'Western La Noscea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 53, 53, 21, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (130, 101, 'sea0Field03', 'Eastern La Noscea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 53, 53, 21, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (131, 101, 'sea0Dungeon01', 'Mistbeard Cove', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (132, 101, 'sea0Dungeon03', 'Cassiopeia Hollow', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (133, 101, 'sea0Town01', 'Limsa Lominsa', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 59, 59, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (134, 202, 'sea0Market01', 'Market Wards', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterMarketSeaS0', 48, 48, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (135, 101, 'sea0Field04', 'Upper La Noscea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 53, 53, 21, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (137, 101, 'sea0Dungeon06', 'U''Ghamaro Mines', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (138, 101, NULL, 'La Noscea', '127.0.0.1', 1989, '', 60, 60, 21, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (139, 112, 'sea0Field05', 'The Cieldalaes', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (140, 202, 'sea0Event01', 'Sailors Ward', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 59, 59, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (141, 101, 'sea0Field01a', 'Lower La Noscea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 53, 53, 21, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (143, 102, 'roc0Field01', 'Coerthas Central Highlands', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 55, 55, 15, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (144, 102, 'roc0Field02', 'Coerthas Eastern Highlands', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 55, 55, 15, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (145, 102, 'roc0Field03', 'Coerthas Eastern Lowlands', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 55, 55, 15, 0, 0, 1, 1, 0, 1);
INSERT INTO zones VALUES (146, 102, NULL, 'Coerthas', '127.0.0.1', 1989, '', 55, 55, 15, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (147, 102, 'roc0Field04', 'Coerthas Central Lowlands', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 55, 55, 15, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (148, 102, 'roc0Field05', 'Coerthas Western Highlands', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 55, 55, 15, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (150, 103, 'fst0Field01', 'Central Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 57, 57, 13, 0, 0, 1, 1, 0, 1);
INSERT INTO zones VALUES (151, 103, 'fst0Field02', 'East Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 57, 57, 13, 0, 0, 1, 1, 0, 1);
INSERT INTO zones VALUES (152, 103, 'fst0Field03', 'North Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 57, 57, 13, 0, 0, 1, 1, 0, 1);
INSERT INTO zones VALUES (153, 103, 'fst0Field04', 'West Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 57, 57, 13, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (154, 103, 'fst0Field05', 'South Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 57, 57, 13, 0, 0, 1, 1, 0, 1);
INSERT INTO zones VALUES (155, 103, 'fst0Town01', 'Gridania', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 51, 51, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (156, 103, NULL, 'The Black Shroud', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (157, 103, 'fst0Dungeon01', 'The Mun[@1F]Tuy Cellars', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 95, 95, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (158, 103, 'fst0Dungeon02', 'The Tam[@1F]Tara Deepcroft', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (159, 103, 'fst0Dungeon03', 'The Thousand Maws of Toto[@1F]Rak', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (160, 204, 'fst0Market01', 'Market Wards', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterMarketFstF0', 48, 48, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (161, 204, 'fst0Event01', 'Peasants Ward', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 51, 51, 13, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (162, 103, 'fst0Field01a', 'Central Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 57, 57, 13, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (164, 106, 'fst0Battle01', 'Central Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleFstF0', 0, 0, 13, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (165, 106, 'fst0Battle02', 'Central Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleFstF0', 0, 0, 13, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (166, 106, 'fst0Battle03', 'Central Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleFstF0', 0, 0, 13, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (167, 106, 'fst0Battle04', 'Central Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleFstF0', 0, 0, 13, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (168, 106, 'fst0Battle05', 'Central Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleFstF0', 0, 0, 13, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (170, 104, 'wil0Field01', 'Central Thanalan', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 62, 62, 25, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (171, 104, 'wil0Field02', 'Eastern Thanalan', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 62, 62, 25, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (172, 104, 'wil0Field03', 'Western Thanalan', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 62, 62, 25, 0, 0, 1, 1, 0, 1);
INSERT INTO zones VALUES (173, 104, 'wil0Field04', 'Northern Thanalan', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 62, 62, 25, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (174, 104, 'wil0Field05', 'Southern Thanalan', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 62, 62, 25, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (175, 104, 'wil0Town01', 'Ul''dah', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 66, 66, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (176, 104, 'wil0Dungeon02', 'Nanawa Mines', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (177, 207, '_jail', '[@1F]', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterJail', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (178, 104, 'wil0Dungeon04', 'Copperbell Mines', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (179, 104, NULL, 'Thanalan', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (180, 205, 'wil0Market01', 'Market Wards', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterMarketWilW0', 48, 48, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (181, 205, 'wil0Event01', 'Merchants Ward', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 45, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (182, 104, NULL, 'Central Thanalan', '127.0.0.1', 1989, '', 68, 68, 25, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (184, 107, 'wil0Battle01', 'Ul''dah', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleWilW0', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (185, 107, 'wil0Battle01', 'Ul''dah', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleWilW0', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (186, 104, 'wil0Battle02', 'Ul''dah', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleWilW0', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (187, 104, 'wil0Battle03', 'Ul''dah', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleWilW0', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (188, 104, 'wil0Battle04', 'Ul''dah', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleWilW0', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (190, 105, 'lak0Field01', 'Mor Dhona', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterLakL0', 49, 49, 11, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (192, 112, 'ocn1Battle01', 'Rhotano Sea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleOcnO1', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (193, 111, 'ocn0Battle02', 'Rhotano Sea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleOcnO0', 7, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (194, 112, 'ocn1Battle03', 'Rhotano Sea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleOcnO1', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (195, 112, 'ocn1Battle04', 'Rhotano Sea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleOcnO1', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (196, 112, 'ocn1Battle05', 'Rhotano Sea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleOcnO1', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (198, 112, 'ocn1Battle06', 'Rhotano Sea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterBattleOcnO1', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (200, 805, 'sea1Cruise01', 'Strait of Merlthor', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterCruiseSeaS1', 65, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (201, 208, 'prv0Cottage00', '[@1F]', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterCottagePrv00', 0, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (204, 101, 'sea0Field02a', 'Western La Noscea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 53, 53, 21, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (205, 101, 'sea0Field03a', 'Eastern La Noscea', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 53, 53, 21, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (206, 103, 'fst0Town01a', 'Gridania', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 51, 51, 13, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (207, 103, 'fst0Field03a', 'North Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 57, 57, 13, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (208, 103, 'fst0Field05a', 'South Shroud', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 57, 57, 13, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (209, 104, 'wil0Town01a', 'Ul''dah', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 66, 66, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (210, 104, NULL, 'Eastern Thanalan', '127.0.0.1', 1989, '', 68, 68, 25, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (211, 104, NULL, 'Western Thanalan', '127.0.0.1', 1989, '', 68, 68, 25, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (230, 101, 'sea0Town01a', 'Limsa Lominsa', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 59, 59, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (231, 102, 'roc0Dungeon01', 'Dzemael Darkhold', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 5, 5, 6, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (232, 202, 'sea0Office01', 'Maelstrom Command', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterOfficeSeaS0', 3, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (233, 205, 'wil0Office01', 'Hall of Flames', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterOfficeWilW0', 4, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (234, 204, 'fst0Office01', 'Adders'' Nest', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterOfficeFstF0', 2, 0, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (235, 101, 'sea0Dungeon04', 'Shposhae', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS0', 95, 95, 0, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (236, 108, 'sea1Field04', 'Locke''s Lie', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS1', 9, 9, 9, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (237, 108, 'sea1Field05', 'Turtleback Island', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterSeaS1', 9, 9, 9, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (238, 103, 'fst0Field04', 'Thornmarch', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterFstF0', 0, 0, 97, 0, 0, 0, 0, 1, 1);
INSERT INTO zones VALUES (239, 102, 'roc0Field02a', 'The Howling Eye', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 0, 0, 104, 0, 0, 0, 0, 1, 0);
INSERT INTO zones VALUES (240, 104, 'wil0Field05a', 'The Bowl of Embers', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 0, 0, 23, 0, 0, 0, 0, 1, 0);
INSERT INTO zones VALUES (244, 209, 'prv0Inn01', 'Inn Room', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterPrvI0', 61, 61, 0, 0, 1, 0, 0, 0, 0);
INSERT INTO zones VALUES (245, 102, 'roc0Dungeon04', 'The Aurum Vale', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 5, 5, 6, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (246, 104, 'wil0Dungeon05', 'Cutter''s Cry', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 5, 5, 6, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (247, 204, NULL, 'North Shroud', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (248, 101, NULL, 'Western La Noscea', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (249, 104, NULL, 'Eastern Thanalan', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (250, 102, 'roc0Field02a', 'The Howling Eye', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 0, 0, 104, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (251, 105, NULL, 'Transmission Tower', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (252, 102, 'roc0Dungeon04', 'The Aurum Vale', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 5, 5, 6, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (253, 102, 'roc0Dungeon04', 'The Aurum Vale', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 5, 5, 6, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (254, 104, 'wil0Dungeon05', 'Cutter''s Cry', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 5, 5, 6, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (255, 104, 'wil0Dungeon05', 'Cutter''s Cry', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterWilW0', 5, 5, 6, 0, 0, 0, 0, 0, 1);
INSERT INTO zones VALUES (256, 102, 'roc0Field02a', 'The Howling Eye', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR0', 0, 0, 104, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (257, 109, 'roc1Field01', 'Rivenroad', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR1', 0, 0, 17, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (258, 204, NULL, 'North Shroud', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (259, 204, NULL, 'North Shroud', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (260, 101, NULL, 'Western La Noscea', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (261, 101, NULL, 'Western La Noscea', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (262, 104, NULL, 'Eastern Thanalan', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (263, 104, NULL, 'Eastern Thanalan', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (264, 105, 'lak0Dungeon01', 'Transmission Tower', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterLakL0', 0, 0, 0, 0, 0, 1, 0, 0, 1);
INSERT INTO zones VALUES (265, 104, NULL, 'The Bowl of Embers', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (266, 105, 'lak0Field01a', 'Mor Dhona', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterLakL0', 49, 49, 11, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (267, 109, 'roc1Field02', 'Rivenroad', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR1', 0, 0, 17, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (268, 109, 'roc1Field03', 'Rivenroad', '127.0.0.1', 1989, '/Area/Zone/ZoneMasterRocR1', 0, 0, 17, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (269, 101, NULL, 'Locke''s Lie', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
INSERT INTO zones VALUES (270, 101, NULL, 'Turtleback Island', '127.0.0.1', 1989, '', 0, 0, 0, 0, 0, 0, 0, 0, 0);
