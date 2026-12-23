from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

if len(sys.argv) != 2:
    raise RuntimeError("usage: zones_seed_tests.py <repo-root>")

REPO_ROOT = Path(sys.argv.pop())

RESOLVED_NAVMESH_ZONE_IDS = {
    128,
    129,
    130,
    131,
    132,
    133,
    135,
    137,
    139,
    141,
    143,
    144,
    145,
    147,
    148,
    150,
    151,
    152,
    153,
    154,
    155,
    157,
    158,
    159,
    160,
    162,
    164,
    165,
    166,
    167,
    168,
    170,
    171,
    172,
    173,
    174,
    175,
    176,
    177,
    178,
    180,
    190,
    193,
    201,
    204,
    205,
    206,
    207,
    208,
    209,
    230,
    231,
    232,
    233,
    234,
    235,
    238,
    245,
    246,
    252,
    253,
    254,
    255,
    264,
}


sys.path.insert(0, str(REPO_ROOT))

from tools.codegen import cli, engine  # noqa: E402


def render_seed(root: Path, family: str) -> dict[str, str]:
    """Render one seed family; map each output path to its content."""

    products = engine.render(root, engine.load_families(root, family), native=False)
    return {product.target["output"]: product.content for product in products}


def copy_descriptors(root: Path) -> None:
    """Copy the seed descriptors, their schema and the zone pins into `root`."""

    descriptors = (REPO_ROOT / "data" / "codegen").glob("*.yaml")
    for source in (
        REPO_ROOT / "data" / "schemas" / "codegen" / "_seed.schema.json",
        REPO_ROOT / "data" / "enums" / "zone.yaml",
        *descriptors,
    ):
        target = root / source.relative_to(REPO_ROOT)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(source.read_bytes())


class SeedCase(unittest.TestCase):
    repo_root = REPO_ROOT

    def assert_reproduces(self, family: str) -> None:
        for output, content in render_seed(self.repo_root, family).items():
            with self.subTest(output=output):
                committed = (self.repo_root / output).read_bytes()
                self.assertEqual(content.encode("utf-8"), committed)

    def temp_root(self) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        copy_descriptors(root)
        return root


class ZoneSeedTests(SeedCase):
    @classmethod
    def setUpClass(cls) -> None:
        family = engine.load_seed_family(REPO_ROOT, "zones")
        cls.rows = {row.raw["id"]: row.raw for row in family.rows}

    def test_builder_reproduces_committed_seed(self) -> None:
        self.assert_reproduces("zones")

    def test_duplicate_zone_id_is_rejected(self) -> None:
        root = self.temp_root()
        for name in ("one", "two"):
            directory = root / "data" / "zones" / name
            directory.mkdir(parents=True)
            (directory / "zone.yaml").write_text("id: 7\n", encoding="utf-8")
        with self.assertRaisesRegex(engine.CodegenError, "duplicate zone id 7"):
            engine.load_seed_family(root, "zones")

    def test_instance_raid_zones_are_seeded(self) -> None:
        for zone_id in (238, 239, 240):
            with self.subTest(zone_id=zone_id):
                self.assertEqual(self.rows[zone_id]["is_instance_raid"], 1)

    def test_public_zone_remains_non_instance(self) -> None:
        self.assertEqual(self.rows[128]["is_instance_raid"], 0)

    def test_peasants_ward_is_loadable(self) -> None:
        # The map server loads only zones with a zone_name.
        seeded = self.rows[161]
        expected = {
            "region_id": 204,
            "zone_name": "fst0Event01",
            "class_path": "/Area/Zone/ZoneMasterFstF0",
            "day_music": 51,
            "night_music": 51,
            "battle_music": 13,
            "load_nav_mesh": 0,
        }
        for field, value in expected.items():
            with self.subTest(field=field):
                self.assertEqual(seeded[field], value)
        self.assertEqual(seeded["place_name"], "Peasants Ward")

    def test_sailors_ward_is_loadable(self) -> None:
        seeded = self.rows[140]
        expected = {
            "region_id": 202,
            "zone_name": "sea0Event01",
            "class_path": "/Area/Zone/ZoneMasterSeaS0",
            "day_music": 59,
            "night_music": 59,
            "battle_music": 0,
            "load_nav_mesh": 0,
        }
        for field, value in expected.items():
            with self.subTest(field=field):
                self.assertEqual(seeded[field], value)
        self.assertEqual(seeded["place_name"], "Sailors Ward")

    def test_city_ward_interiors_share_their_ward_region(self) -> None:
        # Set-map sends the zone row's region, and the client's ward hall
        # layouts are listed under the city's ward region: each Market Wards,
        # Grand Company office and event ward row carries that region, not the
        # field or town region.
        ward_regions = {
            134: 202,
            140: 202,
            232: 202,
            160: 204,
            161: 204,
            234: 204,
            180: 205,
            181: 205,
            233: 205,
        }
        for zone_id, region_id in ward_regions.items():
            with self.subTest(zone_id=zone_id):
                self.assertEqual(self.rows[zone_id]["region_id"], region_id)

    def test_resolved_navmesh_zones_are_enabled(self) -> None:
        enabled = {
            zone_id for zone_id, row in self.rows.items() if row["load_nav_mesh"] == 1
        }
        self.assertEqual(enabled, RESOLVED_NAVMESH_ZONE_IDS)


class ZoneEntranceSeedTests(SeedCase):
    def test_builder_reproduces_committed_seeds(self) -> None:
        for family in ("zone_entrances", "zone_private_areas"):
            with self.subTest(family=family):
                self.assert_reproduces(family)

    def test_private_area_note_travels_with_its_row(self) -> None:
        seeds = render_seed(self.repo_root, "zone_private_areas")
        lines = seeds["sql/zone_private_areas.sql"].splitlines()
        row = next(i for i, line in enumerate(lines) if "VALUES (77, " in line)
        self.assertTrue(lines[row - 1].startswith("-- Row 77 music 47 is the"))

    def _write_zone(self, root: Path, name: str, zone_id: int, records: str) -> None:
        directory = root / "data" / "zones" / name
        directory.mkdir(parents=True)
        (directory / "zone.yaml").write_text(f"id: {zone_id}\n", encoding="utf-8")
        (directory / "entrances.yaml").write_text(records, encoding="utf-8")

    _ENTRANCE = (
        "entrances:\n  - id: 1\n    private_area_name: null\n    spawn_type: 15\n"
        "    spawn_x: 1.0\n    spawn_y: 2.0\n    spawn_z: 3.0\n    spawn_rotation: 0.0\n"
    )

    def test_duplicate_entrance_id_is_rejected(self) -> None:
        root = self.temp_root()
        self._write_zone(root, "one", 7, self._ENTRANCE)
        self._write_zone(root, "two", 8, self._ENTRANCE)
        with self.assertRaisesRegex(engine.CodegenError, "duplicate id 1"):
            render_seed(root, "zone_entrances")

    def test_unpinned_zone_is_rejected(self) -> None:
        root = self.temp_root()
        self._write_zone(root, "one", 7, self._ENTRANCE)
        (root / "data" / "enums" / "zone.yaml").write_text(
            "values:\n  NONE: 0\n  OTHER: 8\n", encoding="utf-8"
        )
        with self.assertRaisesRegex(engine.CodegenError, "zone id 7 has no pin"):
            render_seed(root, "zone_entrances")

    def test_record_file_without_zone_file_is_rejected(self) -> None:
        root = self.temp_root()
        directory = root / "data" / "zones" / "orphan"
        directory.mkdir(parents=True)
        (directory / "entrances.yaml").write_text(self._ENTRANCE, encoding="utf-8")
        with self.assertRaisesRegex(engine.CodegenError, "has no zone.yaml"):
            render_seed(root, "zone_entrances")


class AetheryteLandingSeedTests(SeedCase):
    def test_builder_reproduces_committed_outputs(self) -> None:
        self.assert_reproduces("aetheryte_spawns")

    def test_check_flags_a_stale_seed_and_leaves_it_alone(self) -> None:
        root = self.temp_root()
        for source in (self.repo_root / "data" / "zones").glob("*/zone.yaml"):
            target = root / source.relative_to(self.repo_root)
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(source.read_bytes())
            landings = source.with_name("aetheryte_landings.yaml")
            if landings.is_file():
                (target.parent / landings.name).write_bytes(landings.read_bytes())
        seed = root / "sql" / "aetheryte_spawns.sql"
        seed.parent.mkdir(parents=True)
        seeds = render_seed(root, "aetheryte_spawns")
        seed.write_bytes(seeds["sql/aetheryte_spawns.sql"].encode("utf-8"))
        family = ["--root", str(root), "--family", "aetheryte_spawns"]
        args = [*family, "--check"]
        self.assertEqual(cli.main(args), 1)  # Lua output is missing
        self.assertEqual(cli.main(family), 0)
        self.assertEqual(cli.main(args), 0)
        stale = seed.read_bytes().replace(b"DEFAULT 0,", b"DEFAULT 1,", 1)
        seed.write_bytes(stale)
        self.assertEqual(cli.main(args), 1)
        self.assertEqual(seed.read_bytes(), stale)

    def test_duplicate_aetheryte_id_is_rejected(self) -> None:
        landing = (
            "aetheryte_landings:\n  - id: 1280001\n    place: 'One'\n"
            "    position_x: 1.0\n    position_y: 2.0\n    position_z: 3.0\n"
            "    rotation: 0.0\n"
        )
        root = self.temp_root()
        for name, zone_id in (("one", 7), ("two", 8)):
            directory = root / "data" / "zones" / name
            directory.mkdir(parents=True)
            (directory / "zone.yaml").write_text(f"id: {zone_id}\n", encoding="utf-8")
            (directory / "aetheryte_landings.yaml").write_text(
                landing, encoding="utf-8"
            )
        with self.assertRaisesRegex(engine.CodegenError, "duplicate id 1280001"):
            render_seed(root, "aetheryte_spawns")


class ZoneCrossingSeedTests(SeedCase):
    def test_builder_reproduces_committed_seeds(self) -> None:
        for family in ("zone_lines", "seamless_zone_change_bounds"):
            with self.subTest(family=family):
                self.assert_reproduces(family)

    def test_seamless_rows_are_owned_by_zone_one(self) -> None:
        from tools.codegen.zone_data import zone_directories

        directories = zone_directories(self.repo_root)
        document = (directories[130] / "seamless_bounds.yaml").read_text(
            encoding="utf-8"
        )
        # Row 6 joins zone 130 (zone1) to zone 135 (zone2).
        self.assertIn("- id: 6\n", document)
        self.assertIn("zone2_id: 135\n", document)

    _BOX = "{x1: 0.0, z1: 0.0, x2: 1.0, z2: 1.0, height_min: null, height_max: null}"

    def _write(self, root: Path, name: str, zone_id: int, filename: str, text: str):
        directory = root / "data" / "zones" / name
        directory.mkdir(parents=True, exist_ok=True)
        (directory / "zone.yaml").write_text(f"id: {zone_id}\n", encoding="utf-8")
        (directory / filename).write_text(text, encoding="utf-8")

    def _seamless(self, record_id: int) -> str:
        return (
            f"seamless_bounds:\n  - id: {record_id}\n    region_id: 101\n"
            f"    zone2_id: 9\n    zone1_bounding_box: {self._BOX}\n"
            f"    zone2_bounding_box: {self._BOX}\n"
            f"    merge_bounding_box: {self._BOX}\n"
        )

    def test_duplicate_seamless_id_is_rejected(self) -> None:
        root = self.temp_root()
        self._write(root, "one", 7, "seamless_bounds.yaml", self._seamless(1))
        self._write(root, "two", 8, "seamless_bounds.yaml", self._seamless(1))
        with self.assertRaisesRegex(engine.CodegenError, "duplicate id 1"):
            render_seed(root, "seamless_zone_change_bounds")

    def test_zone_line_box_missing_a_key_is_rejected(self) -> None:
        line = (
            "zone_lines:\n  - id: 1\n"
            "    source_bounding_box: {x1: 0.0, z1: 0.0, x2: 1.0, z2: 1.0}\n"
            "    destination_zone_id: 9\n    spawn_type: 15\n    destination_x: 0.0\n"
            "    destination_y: 0.0\n    destination_z: 0.0\n"
            "    destination_rotation: 0.0\n    destination_lateral_spread: 0.0\n"
        )
        root = self.temp_root()
        self._write(root, "one", 7, "zone_lines.yaml", line)
        with self.assertRaisesRegex(engine.CodegenError, "source_bounding_box keys"):
            render_seed(root, "zone_lines")


class AreaSetupFlagTests(unittest.TestCase):
    # xivl-decomp:docs/actor/actor-instantiation-and-self-player.md, Area setup bundle
    def test_observed_areas_carry_their_captured_flags(self) -> None:
        field = {"is_inn": "0", "can_ride_chocobo": "1", "can_stealth": "1"}
        town = {"is_inn": "0", "can_ride_chocobo": "0", "can_stealth": "0"}
        inn = {"is_inn": "1", "can_ride_chocobo": "0", "can_stealth": "0"}
        expected = dict.fromkeys((145, 150, 151, 152, 154, 172), field)
        expected.update(dict.fromkeys((155, 206), town))
        expected[244] = inn
        actual = {}
        for source in (REPO_ROOT / "data" / "zones").glob("*/zone.yaml"):
            rows = dict(
                line.split(": ", 1)
                for line in source.read_text(encoding="utf-8").splitlines()
                if ": " in line and not line.startswith("#")
            )
            zone_id = int(rows["id"])
            if zone_id in expected:
                actual[zone_id] = {key: rows[key] for key in field}
        self.assertEqual(actual, expected)


if __name__ == "__main__":
    unittest.main()
