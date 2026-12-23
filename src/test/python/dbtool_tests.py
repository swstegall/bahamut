from __future__ import annotations

import argparse
import contextlib
import csv
import hashlib
import importlib.util
import io
import json
import re
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True

REPO_ROOT = Path(__file__).resolve().parents[3]
DBTOOL_PATH = REPO_ROOT / "tools" / "dbtool.py"

spec = importlib.util.spec_from_file_location("dbtool", DBTOOL_PATH)
dbtool = importlib.util.module_from_spec(spec)
assert spec.loader is not None
sys.modules["dbtool"] = dbtool
spec.loader.exec_module(dbtool)

from tools import database, service_log  # noqa: E402


def _seed_rows(path: Path, table: str) -> list[list[str]]:
    prefix = f"INSERT INTO `{table}` VALUES ("
    rows = []
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.startswith(prefix):
            continue
        raw = line[len(prefix) : -2]
        rows.append(
            next(
                csv.reader(
                    [raw],
                    delimiter=",",
                    quotechar="'",
                    doublequote=True,
                    skipinitialspace=True,
                )
            )
        )
    return rows


def _typed_seed_row(row: list[str], reference: tuple) -> tuple:
    # sql/ rows arrive as strings; give them the reference row's types.
    return tuple(type(expected)(value) for value, expected in zip(row, reference))


class DbToolTests(unittest.TestCase):
    def WriteText(self, path: Path, text: str) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def SeedRows(self, path: Path, table: str) -> list[list[str]]:
        return _seed_rows(path, table)

    def DummySettings(self) -> "database.DatabaseSettings":
        return database.DatabaseSettings(
            host="127.0.0.1",
            port=3306,
            login="root",
            password="root",
            database="testdb",
        )

    def FakeConnection(self):
        class _FakeCursor:
            def execute(self, *args, **kwargs) -> None:
                return None

            def fetchone(self):
                return None

        class _FakeConnection:
            def __init__(self) -> None:
                self.closed = False

            def cursor(self):
                return _FakeCursor()

            def close(self) -> None:
                self.closed = True

        return _FakeConnection()

    def WriteMigrationModule(
        self,
        path: Path,
        name: str,
        precondition: bool = True,
        needs_run: bool = True,
        raise_error: bool = False,
    ) -> None:
        body_lines = ["def migrate(cur, db):"]
        if raise_error:
            body_lines.append("    raise RuntimeError('boom')")
        else:
            body_lines.append("    pass")

        self.WriteText(
            path,
            "def migration_name():\n"
            f"    return {name!r}\n"
            "\n"
            "def check_preconditions(cur):\n"
            f"    return {precondition!r}\n"
            "\n"
            "def needs_to_run(cur):\n"
            f"    return {needs_run!r}\n"
            "\n" + "\n".join(body_lines) + "\n",
        )

    def WriteDefaultSettings(self, root: Path) -> None:
        self.WriteText(
            root / "settings" / "default" / "network.lua",
            "bahamut = bahamut or {}\n"
            "bahamut.settings = bahamut.settings or {}\n"
            "bahamut.settings.network =\n"
            "{\n"
            "    SQL_HOST = '127.0.0.1',\n"
            "    SQL_PORT = 3306,\n"
            "    SQL_LOGIN = 'root',\n"
            "    SQL_PASSWORD = 'root',\n"
            "    SQL_DATABASE = 'bahamutdb',\n"
            "}\n",
        )

    def test_settings_merge_default_local_and_environment(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteDefaultSettings(root)
            self.WriteText(
                root / "settings" / "network.lua",
                "bahamut = bahamut or {}\n"
                "bahamut.settings = bahamut.settings or {}\n"
                "bahamut.settings.network =\n"
                "{\n"
                "    SQL_LOGIN = 'local-user',\n"
                "    SQL_PASSWORD = 'local-password',\n"
                "}\n",
            )

            settings = database.LoadDatabaseSettings(
                root,
                {
                    "BAHAMUT_NETWORK_SQL_HOST": "env.local",
                    "BAHAMUT_NETWORK_SQL_DATABASE": "envdb",
                },
            )

        self.assertEqual(settings.host, "env.local")
        self.assertEqual(settings.port, 3306)
        self.assertEqual(settings.login, "local-user")
        self.assertEqual(settings.password, "local-password")
        self.assertEqual(settings.database, "envdb")

    def test_canonical_settings_preserve_bytes_and_ignore_legacy_names(self) -> None:
        legacy = {
            "BAHAMUT_DB_HOST": "legacy.host",
            "BAHAMUT_DB_PORT": "invalid",
            "BAHAMUT_DB_USER": "legacy-user",
            "BAHAMUT_DB_PASSWORD": "legacy-password",
            "BAHAMUT_DB_NAME": "legacy;invalid",
        }
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteDefaultSettings(root)
            self.assertEqual(
                database.LoadDatabaseSettings(root, legacy),
                database.DatabaseSettings(
                    "127.0.0.1", 3306, "root", "root", "bahamutdb"
                ),
            )
            self.WriteText(
                root / "settings" / "network.lua",
                "bahamut.settings.network = {\n"
                "    SQL_HOST = ' local.host ', SQL_PORT = 3307,\n"
                "    SQL_LOGIN = '00456', SQL_PASSWORD = ' 00789 ',\n"
                "    SQL_DATABASE = 'local_db',\n"
                "}\n",
            )
            self.assertEqual(
                database.LoadDatabaseSettings(root, legacy),
                database.DatabaseSettings(
                    " local.host ", 3307, "00456", " 00789 ", "local_db"
                ),
            )
            canonical = {
                "BAHAMUT_NETWORK_SQL_HOST": " 00123 ",
                "BAHAMUT_NETWORK_SQL_PORT": "003308",
                "BAHAMUT_NETWORK_SQL_LOGIN": "00123",
                "BAHAMUT_NETWORK_SQL_PASSWORD": " 00456 ",
                "BAHAMUT_NETWORK_SQL_DATABASE": "00123",
            }
            self.assertEqual(
                database.LoadDatabaseSettings(root, {**legacy, **canonical}),
                database.DatabaseSettings(" 00123 ", 3308, "00123", " 00456 ", "00123"),
            )
            self.assertEqual(
                database.LoadDatabaseSettings(
                    root, {**legacy, **canonical, "BAHAMUT_NETWORK_SQL_PASSWORD": ""}
                ).password,
                "",
            )

    def test_canonical_port_preserves_integer_validation(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteDefaultSettings(root)
            for raw, expected in [
                ("003307", 3307),
                (" 003307 ", 3307),
                ("+003307", 3307),
                ("1", 1),
                ("65535", 65535),
            ]:
                with self.subTest(raw=raw):
                    self.assertEqual(
                        database.LoadDatabaseSettings(
                            root,
                            {
                                "BAHAMUT_DB_PORT": "3307",
                                "BAHAMUT_NETWORK_SQL_PORT": raw,
                            },
                        ).port,
                        expected,
                    )
            for raw, message in [
                ("3306oops", "SQL_PORT must be a number"),
                ("3306.5", "SQL_PORT must be a number"),
                ("", "missing network setting(s): SQL_PORT"),
                ("0", "SQL_PORT must be between 1 and 65535"),
                ("65536", "SQL_PORT must be between 1 and 65535"),
                ("-1", "SQL_PORT must be between 1 and 65535"),
            ]:
                with self.subTest(raw=raw):
                    with self.assertRaises(database.DbToolError) as error:
                        database.LoadDatabaseSettings(
                            root,
                            {
                                "BAHAMUT_DB_PORT": "3307",
                                "BAHAMUT_NETWORK_SQL_PORT": raw,
                            },
                        )
                    self.assertEqual(str(error.exception), message)

    def test_settings_reject_missing_namespace(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteText(
                root / "settings" / "default" / "network.lua",
                "network =\n{\n    SQL_DATABASE = 'missing_namespace_db',\n}\n",
            )

            with self.assertRaises(database.DbToolError):
                database.LoadDatabaseSettings(root, {})

    def test_sql_statement_split_ignores_comments_and_strings(self) -> None:
        statements = dbtool.SplitSqlStatements(
            "-- skip me;\n"
            "DROP TABLE IF EXISTS `sessions`;\n"
            "CREATE TABLE `example` (`text` varchar(32) DEFAULT 'a;b');\n"
            "/* skip this; */\n"
        )

        self.assertEqual(
            statements,
            [
                "DROP TABLE IF EXISTS `sessions`",
                "CREATE TABLE `example` (`text` varchar(32) DEFAULT 'a;b')",
            ],
        )

    def test_sql_files_are_flat_and_sorted(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteText(root / "zeta.sql", "SELECT 1;")
            self.WriteText(root / "alpha.sql", "SELECT 2;")
            self.WriteText(root / "README.md", "not sql")
            self.WriteText(root / "nested/shop_items.sql", "SELECT 3;")
            self.WriteText(root / "nested/gc_seal_shop_items.sql", "SELECT 4;")

            files = dbtool.FindSqlFiles(root)

        self.assertEqual([file.name for file in files], ["alpha.sql", "zeta.sql"])

    def test_parse_module_manifest_strips_inline_comments(self) -> None:
        modules = dbtool.ParseModuleManifest("moda # trailing comment\n")
        self.assertEqual(modules, ["moda"])

    def test_parse_module_manifest_dedups_preserving_first_occurrence(self) -> None:
        modules = dbtool.ParseModuleManifest("moda\nmodb\nmoda\n")
        self.assertEqual(modules, ["moda", "modb"])

    def test_find_module_sql_files_missing_modules_dir_returns_empty(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            modules_dir = Path(temp_dir) / "modules"
            files = dbtool.FindModuleSqlFiles(modules_dir)

        self.assertEqual(files, [])

    def test_find_module_sql_files_missing_init_txt_returns_empty(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            modules_dir = Path(temp_dir) / "modules"
            modules_dir.mkdir()
            files = dbtool.FindModuleSqlFiles(modules_dir)

        self.assertEqual(files, [])

    def test_find_module_sql_files_preserves_manifest_order(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            modules_dir = Path(temp_dir) / "modules"
            self.WriteText(modules_dir / "init.txt", "zmod\namod\n")
            self.WriteText(modules_dir / "zmod" / "z.sql", "SELECT 1;")
            self.WriteText(modules_dir / "amod" / "a.sql", "SELECT 2;")

            files = dbtool.FindModuleSqlFiles(modules_dir)

        self.assertEqual([file.name for file in files], ["z.sql", "a.sql"])

    def test_find_module_sql_files_appends_local_manifest_entries(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            modules_dir = Path(temp_dir) / "modules"
            self.WriteText(modules_dir / "init.txt", "zmod\namod\n")
            self.WriteText(modules_dir / "init.local.txt", "amod\nlocalmod\n")
            self.WriteText(modules_dir / "zmod" / "z.sql", "SELECT 1;")
            self.WriteText(modules_dir / "amod" / "a.sql", "SELECT 2;")
            self.WriteText(modules_dir / "localmod" / "l.sql", "SELECT 3;")

            files = dbtool.FindModuleSqlFiles(modules_dir)

        self.assertEqual([file.name for file in files], ["z.sql", "a.sql", "l.sql"])

    def test_find_module_sql_files_sorted_within_module_and_nested(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            modules_dir = Path(temp_dir) / "modules"
            self.WriteText(modules_dir / "init.txt", "mymod\n")
            self.WriteText(modules_dir / "mymod" / "sql" / "b.sql", "SELECT 1;")
            self.WriteText(modules_dir / "mymod" / "sql" / "a.sql", "SELECT 2;")

            files = dbtool.FindModuleSqlFiles(modules_dir)

        self.assertEqual([file.name for file in files], ["a.sql", "b.sql"])

    def test_find_module_sql_files_module_with_no_sql_contributes_nothing(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            modules_dir = Path(temp_dir) / "modules"
            self.WriteText(modules_dir / "init.txt", "luaonly\n")
            self.WriteText(modules_dir / "luaonly" / "scripts" / "main.lua", "-- lua")

            files = dbtool.FindModuleSqlFiles(modules_dir)

        self.assertEqual(files, [])

    def test_find_module_sql_files_ignores_unlisted_module(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            modules_dir = Path(temp_dir) / "modules"
            self.WriteText(modules_dir / "init.txt", "listed\n")
            self.WriteText(modules_dir / "listed" / "a.sql", "SELECT 1;")
            self.WriteText(modules_dir / "unlisted" / "b.sql", "SELECT 2;")

            files = dbtool.FindModuleSqlFiles(modules_dir)

        self.assertEqual([file.name for file in files], ["a.sql"])

    def test_find_module_sql_files_missing_listed_module_dir_contributes_nothing(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            modules_dir = Path(temp_dir) / "modules"
            self.WriteText(modules_dir / "init.txt", "ghost\nreal\n")
            self.WriteText(modules_dir / "real" / "r.sql", "SELECT 1;")

            files = dbtool.FindModuleSqlFiles(modules_dir)

        self.assertEqual([file.name for file in files], ["r.sql"])

    def test_all_sql_files_apply_base_before_modules(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteText(root / "sql" / "beta.sql", "SELECT 1;")
            self.WriteText(root / "sql" / "zeta.sql", "SELECT 2;")
            self.WriteText(root / "modules" / "init.txt", "mymod\n")
            self.WriteText(root / "modules" / "mymod" / "aaa.sql", "SELECT 3;")

            combined = dbtool.AllSqlFiles(root / "sql", root / "modules")

        self.assertEqual(
            [file.name for file in combined], ["beta.sql", "zeta.sql", "aaa.sql"]
        )

    def test_missing_listed_module_warns_on_stderr(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteText(root / "modules" / "init.txt", "ghost\n")

            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                files = dbtool.FindModuleSqlFiles(root / "modules")

        self.assertEqual(files, [])
        self.assertIn("ghost", stderr.getvalue())

    def test_database_name_rejects_sql_punctuation(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteDefaultSettings(root)

            with self.assertRaises(database.DbToolError):
                database.LoadDatabaseSettings(
                    root, {"BAHAMUT_NETWORK_SQL_DATABASE": "bahamutdb;DROP"}
                )

    def test_settings_allow_empty_password(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteDefaultSettings(root)
            self.WriteText(
                root / "settings" / "network.lua",
                "bahamut = bahamut or {}\n"
                "bahamut.settings = bahamut.settings or {}\n"
                "bahamut.settings.network =\n"
                "{\n"
                "    SQL_PASSWORD = '',\n"
                "}\n",
            )

            settings = database.LoadDatabaseSettings(root, {})

        self.assertEqual(settings.password, "")

    def test_validate_username_accepts_alnum_underscore(self) -> None:
        dbtool.ValidateUsername("user_01")
        dbtool.ValidateUsername("Abc")

    def test_validate_username_accepts_hyphen(self) -> None:
        # The launcher auth contract permits hyphen in usernames, so the
        # dbtool admin path must accept it too.
        dbtool.ValidateUsername("hyphen-name")
        dbtool.ValidateUsername("a-b-c")

    def test_validate_username_rejects_too_short(self) -> None:
        with self.assertRaises(database.DbToolError):
            dbtool.ValidateUsername("ab")

    def test_validate_username_rejects_too_long(self) -> None:
        with self.assertRaises(database.DbToolError):
            dbtool.ValidateUsername("a" * 33)

    def test_validate_username_rejects_special_chars(self) -> None:
        with self.assertRaises(database.DbToolError):
            dbtool.ValidateUsername("user@host")
        with self.assertRaises(database.DbToolError):
            dbtool.ValidateUsername("user name")
        with self.assertRaises(database.DbToolError):
            dbtool.ValidateUsername("user;DROP")
        with self.assertRaises(database.DbToolError):
            dbtool.ValidateUsername("user.dotted")

    def test_validate_password_accepts_in_range(self) -> None:
        dbtool.ValidatePassword("password")
        dbtool.ValidatePassword("a" * 128)

    def test_validate_password_rejects_too_short(self) -> None:
        with self.assertRaises(database.DbToolError):
            dbtool.ValidatePassword("short")

    def test_validate_password_rejects_too_long(self) -> None:
        with self.assertRaises(database.DbToolError):
            dbtool.ValidatePassword("a" * 129)

    def test_hash_password_returns_argon2id_phc(self) -> None:
        phc = dbtool.HashPassword("hunter2hunter")
        self.assertTrue(phc.startswith("$argon2id$v=19$"))
        self.assertIn("m=65536", phc)
        self.assertIn("t=3", phc)
        self.assertIn("p=1", phc)
        self.assertLessEqual(len(phc), 255)

    def test_hash_password_uses_random_salt(self) -> None:
        first = dbtool.HashPassword("hunter2hunter")
        second = dbtool.HashPassword("hunter2hunter")
        self.assertNotEqual(first, second)

    def test_hash_password_validates_input(self) -> None:
        with self.assertRaises(database.DbToolError):
            dbtool.HashPassword("short")

    def test_hash_password_round_trip(self) -> None:
        from argon2 import PasswordHasher

        phc = dbtool.HashPassword("hunter2hunter")
        self.assertTrue(PasswordHasher().verify(phc, "hunter2hunter"))

    def test_create_account_prompts_for_password_without_argv_secret(self) -> None:
        with (
            mock.patch.object(
                dbtool.getpass, "getpass", return_value="hunter2hunter"
            ) as prompt,
            mock.patch.object(dbtool.sys.stdin, "isatty", return_value=True),
            mock.patch.object(dbtool, "CreateAccount", return_value=0) as create,
        ):
            result = dbtool.CommandCreateAccount(
                argparse.Namespace(username="alice", password_stdin=False)
            )

        self.assertEqual(result, 0)
        prompt.assert_called_once_with("Password: ")
        create.assert_called_once_with("alice", "hunter2hunter")

    def test_confirm_treats_end_of_input_as_not_confirmed(self) -> None:
        with (
            mock.patch.object(dbtool.sys.stdin, "isatty", return_value=True),
            mock.patch("builtins.input", side_effect=EOFError),
        ):
            with self.assertRaisesRegex(dbtool.DbToolError, "aborted"):
                dbtool.ConfirmOrRaise("Continue?", False)

    def test_create_account_reads_one_password_line_from_stdin(self) -> None:
        with (
            mock.patch.object(dbtool, "CreateAccount", return_value=0) as create,
            mock.patch.object(
                dbtool.getpass, "getpass", side_effect=AssertionError("prompted")
            ),
        ):
            original_stdin = sys.stdin
            sys.stdin = io.StringIO("hunter2hunter\n")
            try:
                result = dbtool.CommandCreateAccount(
                    argparse.Namespace(username="alice", password_stdin=True)
                )
            finally:
                sys.stdin = original_stdin

        self.assertEqual(result, 0)
        create.assert_called_once_with("alice", "hunter2hunter")

    def test_create_account_noninteractive_prompt_requires_stdin_flag(self) -> None:
        original_stdin = sys.stdin
        sys.stdin = io.StringIO("")
        try:
            with mock.patch.object(dbtool.getpass, "getpass") as prompt:
                with self.assertRaisesRegex(database.DbToolError, "--password-stdin"):
                    dbtool.CommandCreateAccount(
                        argparse.Namespace(username="alice", password_stdin=False)
                    )
            prompt.assert_not_called()
        finally:
            sys.stdin = original_stdin

    def test_create_account_stdin_rejects_missing_password(self) -> None:
        original_stdin = sys.stdin
        sys.stdin = io.StringIO("")
        try:
            with self.assertRaisesRegex(database.DbToolError, "stdin"):
                dbtool.ReadAccountPassword(True)
        finally:
            sys.stdin = original_stdin

    def test_required_schema_tables_include_auth_family(self) -> None:
        self.assertIn("accounts", dbtool.REQUIRED_SCHEMA_TABLES)
        self.assertIn("accounts_sessions", dbtool.REQUIRED_SCHEMA_TABLES)
        self.assertIn("accounts_banned", dbtool.REQUIRED_SCHEMA_TABLES)
        self.assertIn("account_ip_record", dbtool.REQUIRED_SCHEMA_TABLES)

    def test_create_account_parser_rejects_positional_password(self) -> None:
        parser = dbtool.BuildParser()
        with self.assertRaises(SystemExit):
            parser.parse_args(["create-account", "alice", "hunter2hunter"])

    def test_build_admin_reset_lockout_request_targets_admin_path(self) -> None:
        url, body = dbtool.BuildAdminResetLockoutRequest(
            "http://127.0.0.1:8080", "alice"
        )
        self.assertEqual(url, "http://127.0.0.1:8080/api/v1/admin/reset-lockout")
        self.assertEqual(json.loads(body.decode("utf-8")), {"username": "alice"})

    def test_backup_timestamp_is_compact_utc(self) -> None:
        stamp = dbtool.BackupTimestamp()
        self.assertRegex(stamp, r"^\d{8}_\d{6}$")

    def test_service_log_path_strips_bahamut_prefix(self) -> None:
        self.assertEqual(
            service_log.ServiceLogPath(Path("/repo/logs"), "bahamut_map"),
            Path("/repo/logs/map-server.log"),
        )

    def test_command_launch_composes_no_log_redirection(self) -> None:
        # Services own their own console+file sinks; dbtool must not
        # create, delete, truncate, or redirect any log path.
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = Path(temp_dir)
            self.WriteLaunchFixture(repo_root)

            popen_calls: list[tuple[list[str], dict]] = []

            def FakePopen(command, **kwargs):
                popen_calls.append((command, kwargs))
                self.AppendLaunchFixtureLog(repo_root, Path(command[0]).stem)
                return self.LaunchFixtureChild(100 + len(popen_calls))

            unlink_calls: list[Path] = []
            real_unlink = Path.unlink

            def TrackedUnlink(self, *args, **kwargs):
                unlink_calls.append(self)
                return real_unlink(self, *args, **kwargs)

            with (
                mock.patch.object(dbtool, "REPO_ROOT", repo_root),
                mock.patch.object(dbtool.os, "name", "nt"),
                mock.patch.object(dbtool, "KillStrayServices") as kill,
                mock.patch.object(
                    dbtool, "InspectLaunchState", return_value=([], set())
                ),
                mock.patch.object(dbtool, "port_listening", return_value=True),
                mock.patch.object(dbtool, "AuthLaunchHealthy", return_value=True),
                mock.patch.dict(dbtool.os.environ, {}, clear=True),
                mock.patch.object(dbtool.time, "sleep"),
                mock.patch.object(dbtool.subprocess, "Popen", FakePopen),
                mock.patch.object(Path, "unlink", TrackedUnlink),
            ):
                args = argparse.Namespace(
                    config="Release", no_map=False, lua_diag=True, full_hex=False
                )
                result = dbtool.CommandLaunch(args)

            kill.assert_not_called()
            self.assertEqual(result, 0)
            self.assertEqual(len(popen_calls), len(dbtool.SERVICE_NAMES))
            self.assertEqual(
                [Path(command[0]).name for command, _kwargs in popen_calls],
                [f"{name}.exe" for name in dbtool.SERVICE_NAMES],
            )
            for command, kwargs in popen_calls:
                self.assertEqual(len(command), 1)
                self.assertIsNone(kwargs.get("stdout"))
                self.assertIsNone(kwargs.get("stderr"))
                self.assertIn("creationflags", kwargs)

            self.assertEqual(unlink_calls, [])
            self.assertFalse((repo_root / "log").exists())

            env = popen_calls[0][1]["env"]
            self.assertEqual(env["BAHAMUT_DEBUG_LUA"], "1")
            self.assertNotIn("BAHAMUT_DEBUG_PACKETS", env)
            self.assertNotIn("BAHAMUT_DEBUG_IPC", env)
            self.assertNotIn("BAHAMUT_LUA_DIAG", env)
            self.assertNotIn("BAHAMUT_FULL_HEX_LOG", env)

    def test_command_launch_preflights_all_selected_binaries_before_kill(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = Path(temp_dir)
            bin_dir = repo_root / "build" / "bin" / "Release"
            for name in dbtool.SERVICE_NAMES[:-1]:
                self.WriteText(bin_dir / f"{name}.exe", "")

            with (
                mock.patch.object(dbtool, "REPO_ROOT", repo_root),
                mock.patch.object(dbtool.os, "name", "nt"),
                mock.patch.object(dbtool, "KillStrayServices") as kill,
                mock.patch.object(dbtool.subprocess, "Popen") as popen,
            ):
                with self.assertRaisesRegex(
                    database.DbToolError,
                    r"required service binary is missing: .*bahamut_map\.exe",
                ):
                    dbtool.CommandLaunch(
                        argparse.Namespace(
                            config="Release",
                            no_map=False,
                            lua_diag=False,
                            full_hex=False,
                        )
                    )

            kill.assert_not_called()
            popen.assert_not_called()

    def test_command_launch_no_map_does_not_require_or_start_map(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = Path(temp_dir)
            bin_dir = repo_root / "build" / "bin" / "Release"
            self.WriteLaunchFixture(repo_root)
            (bin_dir / "bahamut_map.exe").unlink()

            def FakePopen(command, **_kwargs):
                name = Path(command[0]).stem
                self.AppendLaunchFixtureLog(repo_root, name)
                return self.LaunchFixtureChild(101)

            with (
                mock.patch.object(dbtool, "REPO_ROOT", repo_root),
                mock.patch.object(dbtool.os, "name", "nt"),
                mock.patch.object(dbtool, "KillStrayServices") as kill,
                mock.patch.object(
                    dbtool, "InspectLaunchState", return_value=([], set())
                ),
                mock.patch.object(dbtool, "port_listening", return_value=True),
                mock.patch.object(dbtool, "AuthLaunchHealthy", return_value=True),
                mock.patch.dict(dbtool.os.environ, {}, clear=True),
                mock.patch.object(dbtool.time, "sleep"),
                mock.patch.object(
                    dbtool.subprocess, "Popen", side_effect=FakePopen
                ) as popen,
            ):
                result = dbtool.CommandLaunch(
                    argparse.Namespace(
                        config="Release",
                        no_map=True,
                        lua_diag=False,
                        full_hex=False,
                    )
                )

            kill.assert_not_called()
            self.assertEqual(result, 0)
            self.assertEqual(
                [Path(call.args[0][0]).stem for call in popen.call_args_list],
                list(dbtool.SERVICE_NAMES[:-1]),
            )

    def WriteLaunchFixture(self, repo_root: Path) -> None:
        self.WriteText(
            repo_root / "build/src/common/version.cpp",
            'std::string_view ProjectVersion() { return "fixture-build-dirty"; }\n'
            'std::string_view ProjectCommitDate() { return "fixture date"; }\n',
        )
        for name in dbtool.SERVICE_NAMES:
            self.WriteText(
                repo_root / "build/bin/Release" / f"{name}.exe",
                "\0fixture-build-dirty\0fixture date\0",
            )
        self.WriteText(
            repo_root / "settings/default/network.lua",
            "bahamut.settings.network = {\n"
            "AUTH_BIND_HOST = '127.0.0.1',\nAUTH_BIND_PORT = 8080,\n"
            "LOBBY_BIND_HOST = '127.0.0.1',\nLOBBY_BIND_PORT = 54994,\n"
            "WORLD_BIND_HOST = '127.0.0.1',\nWORLD_BIND_PORT = 54992,\n"
            "ZMQ_IP = '127.0.0.1',\nZMQ_PORT = 54990,\nENABLE_HTTP = false,\n}\n",
        )

    def LaunchFixtureChild(self, pid: int, exit_code=None):
        child = mock.Mock(spec=["pid", "poll", "terminate", "kill", "wait"])
        child.pid = pid
        child.poll.return_value = exit_code

        def stop():
            child.poll.return_value = -15

        child.terminate.side_effect = stop
        child.wait.side_effect = lambda **_kwargs: child.poll.return_value
        return child

    def AppendLaunchFixtureLog(
        self, repo_root: Path, name: str, version="fixture-build-dirty"
    ) -> None:
        token = name.removeprefix("bahamut_")
        messages = [
            "=" * 64,
            f"Begin {token}-server init...",
            f"SHA: {version} (fixture date)",
            dbtool.READINESS_MARKERS[name],
        ]
        if name == "bahamut_map":
            messages.append("listener: production runtime composed")
        path = service_log.ServiceLogPath(repo_root / "logs", name)
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("a", encoding="utf-8") as handle:
            for message in messages:
                handle.write(
                    f"[10/07/26 12:00:00:000][{token}][info] {message} (fixture:1)\n"
                )

    def test_launch_refuses_occupied_port_without_attributing_ownership(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.WriteLaunchFixture(root)
            with (
                mock.patch.object(dbtool, "REPO_ROOT", root),
                mock.patch.dict(dbtool.os.environ, {}, clear=True),
                mock.patch.object(dbtool.os, "name", "nt"),
                mock.patch.object(
                    dbtool, "InspectLaunchState", return_value=([], {8080})
                ),
                mock.patch.object(dbtool, "KillStrayServices") as kill,
                mock.patch.object(dbtool.subprocess, "Popen") as spawn,
                self.assertRaisesRegex(
                    database.DbToolError,
                    "occupied port 8080.*ownership not established",
                ),
            ):
                dbtool.CommandLaunch(dbtool.BuildParser().parse_args(["launch"]))
            spawn.assert_not_called()
            kill.assert_not_called()

    def test_launch_refuses_existing_map_by_exact_executable_identity(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.WriteLaunchFixture(root)
            for name in ("bahamut_auth", "bahamut_map"):
                with self.subTest(service=name):
                    executable = str(root / "other-build" / f"{name}.exe")
                    with (
                        mock.patch.object(dbtool, "REPO_ROOT", root),
                        mock.patch.dict(dbtool.os.environ, {}, clear=True),
                        mock.patch.object(dbtool.os, "name", "nt"),
                        mock.patch.object(
                            dbtool,
                            "InspectLaunchState",
                            return_value=([(name, 901, executable)], set()),
                        ),
                        mock.patch.object(dbtool.subprocess, "Popen") as spawn,
                        self.assertRaisesRegex(database.DbToolError, f"{name} pid 901"),
                    ):
                        dbtool.CommandLaunch(
                            dbtool.BuildParser().parse_args(["launch"])
                        )
                    spawn.assert_not_called()

    def test_launch_inspection_filters_service_names_and_keeps_unattributed_ports(
        self,
    ) -> None:
        result = mock.Mock(
            stdout=json.dumps(
                {
                    "services": [
                        {
                            "Name": "BAHAMUT_MAP.EXE",
                            "ProcessId": 901,
                            "ExecutablePath": "C:/other/bahamut_map.exe",
                        }
                    ],
                    "ports": [8080],
                }
            )
        )
        with (
            mock.patch.object(dbtool.os, "name", "nt"),
            mock.patch.object(dbtool.subprocess, "run", return_value=result) as inspect,
        ):
            processes, ports = dbtool.InspectLaunchState(
                [("bahamut_map", Path("C:/repo/bahamut_map.exe"))]
            )
        self.assertEqual(processes, [("bahamut_map", 901, "C:/other/bahamut_map.exe")])
        self.assertEqual(ports, {8080})
        command = inspect.call_args.args[0]
        self.assertIn("Name='bahamut_map.exe'", command[-1])
        self.assertNotIn("taskkill", command[-1])
        self.assertEqual(inspect.call_args.kwargs["timeout"], 5)
        self.assertIn("creationflags", inspect.call_args.kwargs)

    def test_launch_unreadable_process_inspection_never_spawns(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.WriteLaunchFixture(root)
            with (
                mock.patch.object(dbtool, "REPO_ROOT", root),
                mock.patch.dict(dbtool.os.environ, {}, clear=True),
                mock.patch.object(dbtool.os, "name", "nt"),
                mock.patch.object(
                    dbtool.subprocess, "run", side_effect=OSError("inspection denied")
                ),
                mock.patch.object(dbtool.subprocess, "Popen") as spawn,
                self.assertRaisesRegex(
                    database.DbToolError, "cannot inspect service processes"
                ),
            ):
                dbtool.CommandLaunch(dbtool.BuildParser().parse_args(["launch"]))
            spawn.assert_not_called()

    def test_launch_partial_spawn_failure_stops_only_retained_children(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.WriteLaunchFixture(root)
            owned = self.LaunchFixtureChild(101)
            unowned = self.LaunchFixtureChild(999)
            with (
                mock.patch.object(dbtool, "REPO_ROOT", root),
                mock.patch.dict(dbtool.os.environ, {}, clear=True),
                mock.patch.object(dbtool.os, "name", "nt"),
                mock.patch.object(
                    dbtool, "InspectLaunchState", return_value=([], set())
                ),
                mock.patch.object(dbtool, "KillStrayServices") as kill,
                mock.patch.object(
                    dbtool.subprocess,
                    "Popen",
                    side_effect=[owned, OSError("spawn refused")],
                ),
                self.assertRaisesRegex(
                    database.DbToolError,
                    "launch failed in bahamut_lobby.*spawn refused.*bahamut_auth pid 101",
                ),
            ):
                dbtool.CommandLaunch(dbtool.BuildParser().parse_args(["launch"]))
            owned.terminate.assert_called_once()
            owned.wait.assert_called_once()
            unowned.terminate.assert_not_called()
            unowned.kill.assert_not_called()
            kill.assert_not_called()

    def test_launch_early_child_exit_stops_before_spawning_next_service(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.WriteLaunchFixture(root)
            child = self.LaunchFixtureChild(101, 7)
            with (
                mock.patch.object(dbtool, "REPO_ROOT", root),
                mock.patch.dict(dbtool.os.environ, {}, clear=True),
                mock.patch.object(dbtool.os, "name", "nt"),
                mock.patch.object(
                    dbtool, "InspectLaunchState", return_value=([], set())
                ),
                mock.patch.object(
                    dbtool.subprocess, "Popen", return_value=child
                ) as spawn,
                self.assertRaisesRegex(
                    database.DbToolError, "bahamut_auth exited.*exit 7"
                ),
            ):
                dbtool.CommandLaunch(dbtool.BuildParser().parse_args(["launch"]))
            self.assertEqual(spawn.call_count, 1)
            child.terminate.assert_not_called()

    def test_launch_old_ready_logs_timeout_and_cleanup_owned_children(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.WriteLaunchFixture(root)
            for name in dbtool.SERVICE_NAMES:
                self.AppendLaunchFixtureLog(root, name)
            children = [self.LaunchFixtureChild(101 + index) for index in range(4)]
            clock = [0.0]

            def advance(_seconds):
                clock[0] += 30.0

            with (
                mock.patch.object(dbtool, "REPO_ROOT", root),
                mock.patch.dict(dbtool.os.environ, {}, clear=True),
                mock.patch.object(dbtool.os, "name", "nt"),
                mock.patch.object(
                    dbtool, "InspectLaunchState", return_value=([], set())
                ),
                mock.patch.object(dbtool.subprocess, "Popen", side_effect=children),
                mock.patch.object(
                    dbtool.time, "monotonic", side_effect=lambda: clock[0]
                ),
                mock.patch.object(dbtool.time, "sleep", side_effect=advance),
                mock.patch.object(dbtool, "port_listening", return_value=True),
                mock.patch.object(dbtool, "AuthLaunchHealthy", return_value=True),
                self.assertRaisesRegex(
                    database.DbToolError,
                    "readiness timed out after 30s.*owned children stopped",
                ),
            ):
                dbtool.CommandLaunch(dbtool.BuildParser().parse_args(["launch"]))
            for child in children:
                child.terminate.assert_called_once()
                child.wait.assert_called_once()

    def test_launch_log_window_requires_one_append_in_the_same_file(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            path = service_log.ServiceLogPath(root / "logs", "bahamut_map")
            self.AppendLaunchFixtureLog(root, "bahamut_map", "old-build")
            boundary = service_log.SnapshotLaunchLog(path)
            self.assertEqual(service_log.ReadLogRegion(path, boundary), ([], False))
            self.AppendLaunchFixtureLog(root, "bahamut_map")
            lines, found = service_log.ReadLogRegion(path, boundary)
            self.assertTrue(found)
            self.assertTrue(any("fixture-build-dirty" in line for line in lines))
            self.assertFalse(any("old-build" in line for line in lines))
            self.AppendLaunchFixtureLog(root, "bahamut_map")
            with self.assertRaisesRegex(database.DbToolError, "another invocation"):
                service_log.ReadLogRegion(path, boundary)
            replacement = path.with_suffix(".replacement")
            replacement.write_text(path.read_text() + "new replacement bytes\n")
            replacement.replace(path)
            with self.assertRaisesRegex(database.DbToolError, "replaced or truncated"):
                service_log.ReadLogRegion(path, boundary)

    def test_launch_log_window_rejects_truncate_and_refill(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "auth-server.log"
            path.write_text("captured original\n")
            boundary = service_log.SnapshotLaunchLog(path)
            path.write_text("replacement prefix longer than the original\n")
            with self.assertRaisesRegex(database.DbToolError, "preimage changed"):
                service_log.ReadLogRegion(path, boundary)
            path.write_text("")
            with self.assertRaisesRegex(database.DbToolError, "replaced or truncated"):
                service_log.ReadLogRegion(path, boundary)

    def test_launch_startup_sha_must_match_the_selected_dirty_artifact(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.WriteLaunchFixture(root)
            children = []

            def spawn(command, **_kwargs):
                name = Path(command[0]).stem
                self.AppendLaunchFixtureLog(root, name, "other-build")
                child = self.LaunchFixtureChild(101 + len(children))
                children.append(child)
                return child

            with (
                mock.patch.object(dbtool, "REPO_ROOT", root),
                mock.patch.dict(dbtool.os.environ, {}, clear=True),
                mock.patch.object(dbtool.os, "name", "nt"),
                mock.patch.object(
                    dbtool, "InspectLaunchState", return_value=([], set())
                ),
                mock.patch.object(dbtool.subprocess, "Popen", side_effect=spawn),
                self.assertRaisesRegex(
                    database.DbToolError,
                    "startup identity differs from its selected artifact",
                ),
            ):
                dbtool.CommandLaunch(dbtool.BuildParser().parse_args(["launch"]))
            for child in children:
                child.terminate.assert_called_once()

    def test_launch_artifact_identity_uses_generated_source_and_binary_not_git(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.WriteLaunchFixture(root)
            artifact = root / "build/bin/Release/bahamut_auth.exe"
            with (
                mock.patch.object(dbtool, "REPO_ROOT", root),
                mock.patch.dict(dbtool.os.environ, {}, clear=True),
                mock.patch.object(dbtool.subprocess, "run") as git,
            ):
                version, date, digest = dbtool.LaunchArtifactIdentity(artifact)
                self.assertEqual(
                    (version, date), ("fixture-build-dirty", "fixture date")
                )
                self.assertEqual(
                    digest, hashlib.sha256(artifact.read_bytes()).hexdigest()
                )
                artifact.write_bytes(b"\0other-build\0fixture date\0")
                with self.assertRaisesRegex(
                    database.DbToolError,
                    "does not contain the generated build identity",
                ):
                    dbtool.LaunchArtifactIdentity(artifact)
            git.assert_not_called()

    def test_launch_auth_probe_is_health_only(self) -> None:
        connection = mock.Mock()
        connection.getresponse.return_value.status = 200
        connection.getresponse.return_value.read.return_value = b'{"status":"ok"}'
        with mock.patch.object(
            dbtool.http.client, "HTTPConnection", return_value=connection
        ) as http:
            self.assertTrue(dbtool.AuthLaunchHealthy(("127.0.0.1", 18080)))
            connection.getresponse.return_value.status = 503
            self.assertFalse(dbtool.AuthLaunchHealthy(("127.0.0.1", 18080)))
        http.assert_called_with("127.0.0.1", 18080, timeout=0.5)
        connection.request.assert_called_with("GET", "/healthz")
        self.assertEqual(connection.close.call_count, 2)

    def test_launch_endpoints_follow_local_and_canonical_environment_overrides(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.WriteLaunchFixture(root)
            self.WriteText(
                root / "settings/network.lua",
                "bahamut.settings.network.LOBBY_BIND_PORT = 15494\n",
            )
            with (
                mock.patch.object(dbtool, "REPO_ROOT", root),
                mock.patch.dict(
                    dbtool.os.environ,
                    {
                        "BAHAMUT_NETWORK_AUTH_BIND_PORT": "18080",
                        "BAHAMUT_BIND_HOST": "0.0.0.0",
                    },
                    clear=True,
                ),
            ):
                endpoints = dbtool.LaunchEndpoints(dbtool.SERVICE_NAMES)
            self.assertEqual(endpoints["bahamut_auth"], (("127.0.0.1", 18080),))
            self.assertEqual(endpoints["bahamut_lobby"], (("127.0.0.1", 15494),))
            self.assertEqual(
                endpoints["bahamut_world"], (("127.0.0.1", 54992), ("127.0.0.1", 54990))
            )
            self.assertEqual(endpoints["bahamut_map"], ())

    def test_launch_cleanup_force_wait_is_bounded_and_reports_failure(self) -> None:
        owned = self.LaunchFixtureChild(101)
        unowned = self.LaunchFixtureChild(999)
        owned.wait.side_effect = dbtool.subprocess.TimeoutExpired("owned", 5)
        owned.kill.side_effect = OSError("child handle refused")
        with mock.patch.object(dbtool.time, "monotonic", return_value=0):
            failures = dbtool.StopLaunchChildren([("bahamut_auth", owned)])
        owned.terminate.assert_called_once()
        owned.kill.assert_called_once()
        self.assertEqual(
            [call.kwargs["timeout"] for call in owned.wait.call_args_list], [5, 5]
        )
        self.assertTrue(any("kill failed" in failure for failure in failures))
        self.assertTrue(any("cleanup incomplete" in failure for failure in failures))
        unowned.terminate.assert_not_called()
        unowned.kill.assert_not_called()

    def test_resolve_seed_files_refuses_protected_table(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            sql_dir = Path(temp_dir)
            with self.assertRaises(database.DbToolError):
                dbtool.ResolveSeedFiles(["accounts"], sql_dir)
            self.WriteText(
                sql_dir / "chara_armoire.sql", "CREATE TABLE chara_armoire (id int);"
            )
            self.assertIn("chara_armoire", dbtool.PROTECTED_SEED_TABLES)
            with self.assertRaisesRegex(
                database.DbToolError, "chara_armoire is protected"
            ):
                dbtool.ResolveSeedFiles(["chara_armoire"], sql_dir)

    def test_resolve_seed_files_refuses_lua_shop_stock(self) -> None:
        for table in ("shop_items", "gc_seal_shop_items"):
            with self.subTest(table=table), tempfile.TemporaryDirectory() as directory:
                modules = Path(directory) / "modules"
                self.WriteText(modules / "init.txt", "operator\n")
                path = modules / "operator" / (table + ".sql")
                self.WriteText(
                    path,
                    f"CREATE TABLE `{table}` (id int); INSERT INTO `{table}` VALUES (1);",
                )
                self.assertEqual(dbtool.FindModuleSqlFiles(modules), [path])
                with self.assertRaisesRegex(database.DbToolError, "Lua shop stock"):
                    dbtool.ResolveSeedFiles([table], path.parent)
                for content in (
                    path.read_text(),
                    f"INSERT INTO `{table}` VALUES (1);",
                    f"CREATE TABLE unrelated (id int); CREATE TABLE `{table}` (id int);",
                    f"RENAME TABLE unrelated TO `{table}`;",
                ):
                    self.WriteText(path, content)
                    with self.assertRaisesRegex(database.DbToolError, "Lua shop stock"):
                        dbtool.ValidateRefreshTableProtection([path])
                    with (
                        mock.patch.object(dbtool, "ImportMariaDb") as driver,
                        mock.patch.object(dbtool, "Connect") as connect,
                        self.assertRaisesRegex(database.DbToolError, "Lua shop stock"),
                    ):
                        dbtool.ApplySqlFiles(self.DummySettings(), [path])
                    driver.assert_not_called()
                    connect.assert_not_called()
                self.WriteText(path.parent / "nested" / path.name, path.read_text())
                with self.assertRaisesRegex(database.DbToolError, "seed table name"):
                    dbtool.ResolveSeedFiles(["nested/" + table], path.parent)

    def test_activity_seed_authority_refuses_current_and_historical_aliases(
        self,
    ) -> None:
        families = (
            (dbtool.LUA_GATHERING_TABLES, "gathering"),
            (dbtool.LUA_FISHING_TABLES, "fishing"),
        )
        for table, family in (
            (table, family) for tables, family in families for table in sorted(tables)
        ):
            with self.subTest(table=table), tempfile.TemporaryDirectory() as directory:
                modules = Path(directory) / "modules"
                path = modules / "fishing" / "sql" / (table + ".sql")
                self.WriteText(modules / "init.txt", "fishing\n")
                self.WriteText(
                    path,
                    f"CREATE TABLE `{table}` (id int); INSERT INTO `{table}` VALUES (1);",
                )
                self.assertEqual(dbtool.FindModuleSqlFiles(modules), [path])
                with self.assertRaisesRegex(
                    database.DbToolError, f"Lua {family} catalog"
                ):
                    dbtool.ResolveSeedFiles([table], path.parent)
                for content in (
                    path.read_text(),
                    f"INSERT INTO `{table}` VALUES (1);",
                    f"CREATE TABLE unrelated (id int); CREATE TABLE `{table}` (id int);",
                    f"RENAME TABLE unrelated TO `{table}`;",
                ):
                    self.WriteText(path, content)
                    with self.assertRaisesRegex(
                        database.DbToolError, f"Lua {family} catalog"
                    ):
                        dbtool.ValidateRefreshTableProtection([path])
                    with (
                        mock.patch.object(dbtool, "ImportMariaDb") as driver,
                        mock.patch.object(dbtool, "Connect") as connect,
                        self.assertRaisesRegex(
                            database.DbToolError, f"Lua {family} catalog"
                        ),
                    ):
                        dbtool.ApplySqlFiles(self.DummySettings(), [path])
                    driver.assert_not_called()
                    connect.assert_not_called()
        dbtool.ValidateLuaCatalogSqlAuthority(
            Path("unrelated.sql"),
            [
                "INSERT INTO unrelated VALUES ('shop_items','gc_seal_shop_items','gathering_points','fishing_pools','server_fishing_bait_rules');"
            ],
        )

    def test_resolve_seed_files_refuses_missing_file(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            sql_dir = Path(temp_dir)
            with self.assertRaises(database.DbToolError):
                dbtool.ResolveSeedFiles(["nonexistent_table"], sql_dir)

    def test_resolve_seed_files_returns_resolved_paths(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            sql_dir = Path(temp_dir)
            self.WriteText(sql_dir / "actor_spawn_locations.sql", "SELECT 1;")

            files = dbtool.ResolveSeedFiles(["actor_spawn_locations"], sql_dir)

        self.assertEqual([f.name for f in files], ["actor_spawn_locations.sql"])

    def test_statements_for_refresh_structure_file_strips_leading_drop(self) -> None:
        statements = [
            "DROP TABLE IF EXISTS `accounts`",
            "CREATE TABLE IF NOT EXISTS `accounts` (id int)",
        ]
        is_content, to_run = dbtool.StatementsForRefresh(statements)
        self.assertFalse(is_content)
        self.assertEqual(to_run, ["CREATE TABLE IF NOT EXISTS `accounts` (id int)"])

    def test_validate_refresh_table_protection_aborts_protected_with_insert(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            sql_dir = Path(temp_dir)
            self.WriteText(
                sql_dir / "chara.sql",
                "DROP TABLE IF EXISTS `chara`;\n"
                "CREATE TABLE IF NOT EXISTS `chara` (`id` int);\n"
                "INSERT INTO `chara` VALUES (1);\n",
            )

            with self.assertRaises(database.DbToolError):
                dbtool.ValidateRefreshTableProtection([sql_dir / "chara.sql"])

    def test_validate_refresh_table_protection_aborts_unprotected_without_insert(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            sql_dir = Path(temp_dir)
            self.WriteText(
                sql_dir / "mystery.sql",
                "DROP TABLE IF EXISTS `mystery`;\n"
                "CREATE TABLE IF NOT EXISTS `mystery` (`id` int);\n",
            )

            with self.assertRaises(database.DbToolError):
                dbtool.ValidateRefreshTableProtection([sql_dir / "mystery.sql"])

    def test_validate_refresh_table_protection_allows_unseeded_content_table(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            sql_dir = Path(temp_dir)
            table_name = "test_unseeded_content"
            self.WriteText(
                sql_dir / f"{table_name}.sql",
                f"DROP TABLE IF EXISTS `{table_name}`;\n"
                f"CREATE TABLE IF NOT EXISTS `{table_name}` (`id` int);\n",
            )

            with mock.patch.object(dbtool, "UNSEEDED_CONTENT_TABLES", {table_name}):
                dbtool.ValidateRefreshTableProtection([sql_dir / f"{table_name}.sql"])

    def test_validate_refresh_table_protection_aborts_unseeded_table_with_insert(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            sql_dir = Path(temp_dir)
            table_name = "test_unseeded_content"
            self.WriteText(
                sql_dir / f"{table_name}.sql",
                f"DROP TABLE IF EXISTS `{table_name}`;\n"
                f"CREATE TABLE IF NOT EXISTS `{table_name}` (`id` int);\n"
                f"INSERT INTO `{table_name}` VALUES (1);\n",
            )

            with mock.patch.object(dbtool, "UNSEEDED_CONTENT_TABLES", {table_name}):
                with self.assertRaisesRegex(
                    database.DbToolError, "remove it from UNSEEDED_CONTENT_TABLES"
                ):
                    dbtool.ValidateRefreshTableProtection(
                        [sql_dir / f"{table_name}.sql"]
                    )

    def test_validate_refresh_table_protection_real_sql_tree_has_no_divergence(
        self,
    ) -> None:
        # Runs the real validation against the checked-in sql/ tree (file
        # parsing only, no DB) so sql/ and the two protection lists can
        # never drift apart silently.
        dbtool.ValidateRefreshTableProtection(dbtool.FindSqlFiles())

    def test_exp_level_growth_seed_has_exact_final_1x_rows(self) -> None:
        path = REPO_ROOT / "sql" / "exp_level_growth.sql"
        statements = dbtool.SplitSqlStatements(path.read_text(encoding="utf-8"))
        create = next(
            statement for statement in statements if "CREATE TABLE" in statement
        )

        self.assertEqual(dbtool.ExtractSeedTableName(statements), "exp_level_growth")
        for column in (
            "`level` tinyint(3) unsigned NOT NULL",
            "`exp_to_next_level` int(10) unsigned NOT NULL",
            "`physical_bonus_point` tinyint(3) unsigned DEFAULT NULL",
            "`physical_bonus_max_per_attribute` tinyint(3) unsigned DEFAULT NULL",
            "PRIMARY KEY (`level`)",
        ):
            self.assertIn(column, create)

        rows = self.SeedRows(path, "exp_level_growth")
        self.assertEqual(len(rows), 50)
        self.assertEqual([int(row[0]) for row in rows], list(range(1, 51)))
        self.assertEqual(
            [int(row[1]) for row in rows],
            [
                570,
                700,
                880,
                1100,
                1500,
                1800,
                2300,
                3200,
                4300,
                5000,
                5900,
                6800,
                7700,
                8700,
                9700,
                11000,
                12000,
                13000,
                15000,
                16000,
                20000,
                22000,
                23000,
                25000,
                27000,
                29000,
                31000,
                33000,
                35000,
                38000,
                45000,
                47000,
                50000,
                53000,
                56000,
                59000,
                62000,
                65000,
                68000,
                71000,
                74000,
                78000,
                81000,
                85000,
                89000,
                92000,
                96000,
                100000,
                100000,
                110000,
            ],
        )
        self.assertEqual(
            rows[:9],
            [
                [str(level), str(exp), "NULL", "NULL"]
                for level, exp in zip(
                    range(1, 10), [570, 700, 880, 1100, 1500, 1800, 2300, 3200, 4300]
                )
            ],
        )
        self.assertEqual(rows[9], ["10", "5000", "5", "3"])
        self.assertEqual(rows[-1], ["50", "110000", "45", "23"])

    def test_custom_attributes_seed_has_per_class_unsigned_spent_shape(self) -> None:
        path = REPO_ROOT / "sql" / "chara_custom_attributes.sql"
        statements = dbtool.SplitSqlStatements(path.read_text(encoding="utf-8"))
        create = next(
            statement for statement in statements if "CREATE TABLE" in statement
        )

        self.assertNotIn("points_remaining", create)
        self.assertIn("PRIMARY KEY (`character_id`, `class_id`)", create)
        self.assertIn("`class_id` smallint(5) unsigned NOT NULL", create)
        for column in (
            "strength",
            "vitality",
            "dexterity",
            "intelligence",
            "mind",
            "piety",
        ):
            self.assertIn(
                f"`{column}_spent` int(10) unsigned NOT NULL DEFAULT 0", create
            )

    def test_character_parametersave_seed_keeps_only_live_state(self) -> None:
        path = REPO_ROOT / "sql" / "chara_parametersave.sql"
        statements = dbtool.SplitSqlStatements(path.read_text(encoding="utf-8"))
        create = next(
            statement for statement in statements if "CREATE TABLE" in statement
        )

        for column in ("character_id", "hp", "mp", "main_skill"):
            self.assertIn(f"`{column}`", create)
        for column in ("hp_max", "mp_max", "main_skill_level"):
            self.assertNotIn(f"`{column}`", create)

    def test_required_schema_tables_include_exp_level_growth(self) -> None:
        self.assertIn("exp_level_growth", dbtool.REQUIRED_SCHEMA_TABLES)

    def test_refresh_database_aborts_before_connecting_on_divergence(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            sql_dir = Path(temp_dir)
            mystery = sql_dir / "mystery.sql"
            self.WriteText(
                mystery,
                "DROP TABLE IF EXISTS `mystery`;\n"
                "CREATE TABLE IF NOT EXISTS `mystery` (`id` int);\n",
            )

            settings = self.DummySettings()
            connect_calls: list[object] = []

            def FakeConnect(*args, **kwargs):
                connect_calls.append((args, kwargs))
                return self.FakeConnection()

            with (
                mock.patch.object(dbtool, "FindSqlFiles", return_value=[mystery]),
                mock.patch.object(dbtool, "Connect", FakeConnect),
            ):
                with self.assertRaises(database.DbToolError):
                    dbtool.RefreshDatabase(settings)

            self.assertEqual(connect_calls, [])

    def test_refresh_database_disables_fk_checks_before_reseeding(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            sql_dir = Path(temp_dir)
            content = sql_dir / "servers.sql"
            self.WriteText(
                content,
                "DROP TABLE IF EXISTS `servers`;\n"
                "CREATE TABLE IF NOT EXISTS `servers` (`id` int);\n"
                "INSERT INTO `servers` VALUES (1);\n",
            )

            executed: list[str] = []

            class _RecordingCursor:
                def execute(self, statement, *args, **kwargs) -> None:
                    executed.append(statement)

            class _RecordingConnection:
                def cursor(self):
                    return _RecordingCursor()

                def close(self) -> None:
                    return None

            settings = self.DummySettings()
            with (
                mock.patch.object(dbtool, "REPO_ROOT", sql_dir),
                mock.patch.object(dbtool, "FindSqlFiles", return_value=[content]),
                mock.patch.object(dbtool, "ImportMariaDb", return_value=mock.Mock()),
                mock.patch.object(
                    dbtool, "Connect", return_value=_RecordingConnection()
                ),
            ):
                dbtool.RefreshDatabase(settings)

            # Retained tables hold foreign keys into reseeded content tables
            # (world_admission_credentials -> servers), so the session must disable FK
            # checks before the first DROP or the reseed fails outright.
            self.assertEqual(executed[0], "SET SESSION foreign_key_checks = 0")
            self.assertIn("DROP TABLE IF EXISTS `servers`", executed[1:])

    def DumpText(self, body: str = "CREATE TABLE `accounts` (id int);\n") -> str:
        return body + "-- Dump completed on 2026-06-24 12:00:00\n"

    def ValidateDumpAt(self, dump: Path) -> None:
        with dbtool.OpenDumpFile(dump) as handle:
            dbtool.ValidateDump(handle, dump)

    def test_validate_dump_file_accepts_trailer_followed_by_blank_lines(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            dump = Path(temp_dir) / "testdb_20260624_120000.sql"
            self.WriteText(dump, self.DumpText() + "\n   \n\n")

            self.ValidateDumpAt(dump)

    def test_validate_dump_file_refuses_trailer_before_truncated_end(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            dump = Path(temp_dir) / "testdb_20260624_120000.sql"
            self.WriteText(
                dump,
                self.DumpText() + "INSERT INTO `accounts` VALUES (1,'a'),(2,",
            )

            with self.assertRaisesRegex(
                database.DbToolError, "dump has no completion trailer"
            ):
                self.ValidateDumpAt(dump)

    def test_validate_dump_file_reads_only_the_end_of_a_large_dump(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            dump = Path(temp_dir) / "testdb_20260624_120000.sql"
            self.WriteText(
                dump,
                "INSERT INTO `accounts` VALUES (1);\n" * 2000 + self.DumpText(""),
            )
            self.assertGreater(dump.stat().st_size, dbtool.DUMP_TAIL_BYTES)

            self.ValidateDumpAt(dump)

    def test_validate_dump_refuses_trailer_text_cut_at_the_read_window(self) -> None:
        window = dbtool.DUMP_TRAILER.ljust(dbtool.DUMP_TAIL_BYTES, b"x")
        with tempfile.TemporaryDirectory() as temp_dir:
            dump = Path(temp_dir) / "testdb_20260624_120000.sql"
            dump.write_bytes(b"INSERT INTO `accounts` VALUES (" + window)

            with self.assertRaisesRegex(
                database.DbToolError, "dump has no completion trailer"
            ):
                self.ValidateDumpAt(dump)

    def test_validated_dump_hands_a_child_process_the_whole_file(self) -> None:
        # The load tool reads the descriptor, not the Python file object.
        echo = "import sys; sys.stdout.buffer.write(sys.stdin.buffer.read())"
        with tempfile.TemporaryDirectory() as temp_dir:
            dump = Path(temp_dir) / "testdb_20260624_120000.sql"
            dump.write_bytes(self.DumpText().encode())
            with dbtool.OpenDumpFile(dump) as handle:
                dbtool.ValidateDump(handle, dump)
                child = subprocess.run(
                    [sys.executable, "-c", echo],
                    stdin=handle,
                    check=True,
                    capture_output=True,
                )

            self.assertEqual(child.stdout, dump.read_bytes())

    def test_restore_refuses_unusable_dump_before_connection(self) -> None:
        settings = self.DummySettings()
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            self.WriteText(root / "empty.sql", "")
            self.WriteText(
                root / "truncated.sql", "CREATE TABLE `accounts` (id int);\n"
            )
            (root / "snapshot").mkdir()
            cases = (
                ("missing", root / "missing.sql", "not found"),
                ("directory", root / "snapshot", "pass the .sql dump file"),
                ("empty", root / "empty.sql", "dump file is empty"),
                ("no trailer", root / "truncated.sql", "no completion trailer"),
            )
            for label, target, message in cases:
                with (
                    self.subTest(label),
                    mock.patch.object(
                        dbtool, "LoadDatabaseSettings", return_value=settings
                    ),
                    mock.patch.object(dbtool, "FindLoadTool") as find_load_tool,
                    mock.patch.object(dbtool, "ConfirmOrRaise") as confirm,
                    mock.patch.object(dbtool, "Connect") as connect,
                    mock.patch.object(dbtool, "CreateDatabase") as create_database,
                    mock.patch.object(dbtool.subprocess, "run") as run,
                ):
                    with self.assertRaisesRegex(database.DbToolError, message):
                        dbtool.CommandRestore(
                            argparse.Namespace(path=str(target), raw=True, yes=True)
                        )

                    find_load_tool.assert_not_called()
                    confirm.assert_not_called()
                    connect.assert_not_called()
                    create_database.assert_not_called()
                    run.assert_not_called()

    def test_restore_loads_the_given_dump_file(self) -> None:
        settings = self.DummySettings()
        text = self.DumpText()
        loaded: list[tuple[str, bytes]] = []

        def FakeRun(_command, **kwargs):
            loaded.append((kwargs["stdin"].name, kwargs["stdin"].read()))
            return mock.Mock()

        with tempfile.TemporaryDirectory() as temp_dir:
            dump = Path(temp_dir) / "testdb_20260624_120000.sql"
            self.WriteText(dump, text)
            expected = dump.read_bytes()

            with (
                mock.patch.object(
                    dbtool, "LoadDatabaseSettings", return_value=settings
                ),
                mock.patch.object(dbtool, "FindLoadTool", return_value="mariadb"),
                mock.patch.object(dbtool, "ConfirmOrRaise"),
                mock.patch.object(
                    dbtool, "Connect", return_value=self.FakeConnection()
                ),
                mock.patch.object(dbtool, "CreateDatabase"),
                mock.patch.object(dbtool.subprocess, "run", side_effect=FakeRun),
            ):
                result = dbtool.CommandRestore(
                    argparse.Namespace(path=str(dump), raw=True, yes=True)
                )

        self.assertEqual(result, 0)
        self.assertEqual(loaded, [(str(dump), expected)])

    def test_build_kill_command_uses_exact_image_match_on_windows(self) -> None:
        # The exact-match flags are what keep bahamut-launcher-shell.exe safe;
        # a wildcard or substring regression must fail here.
        with mock.patch.object(dbtool.os, "name", "nt"):
            self.assertEqual(
                dbtool.BuildKillCommand("bahamut_auth"),
                ["taskkill", "/F", "/IM", "bahamut_auth.exe"],
            )

    def test_build_kill_command_uses_exact_name_match_on_posix(self) -> None:
        with mock.patch.object(dbtool.os, "name", "posix"):
            self.assertEqual(
                dbtool.BuildKillCommand("bahamut_map"),
                ["pkill", "-x", "bahamut_map"],
            )

    def test_build_kill_command_never_emits_a_wildcard(self) -> None:
        for os_name in ("nt", "posix"):
            with mock.patch.object(dbtool.os, "name", os_name):
                for name in dbtool.SERVICE_NAMES:
                    for token in dbtool.BuildKillCommand(name):
                        self.assertNotIn("*", token)

    def test_build_backup_command_omits_password_and_writes_result_file(self) -> None:
        settings = database.DatabaseSettings(
            host="127.0.0.1",
            port=3306,
            login="root",
            password="super-secret",
            database="bahamutdb",
        )
        output = Path("/tmp/backups/bahamutdb_20260624_120000.sql")
        command = dbtool.BuildBackupCommand("mariadb-dump", settings, output)

        self.assertEqual(command[0], "mariadb-dump")
        self.assertEqual(command[-1], "bahamutdb")
        self.assertIn("--result-file", command)
        self.assertEqual(command[command.index("--result-file") + 1], str(output))
        self.assertNotIn("super-secret", command)
        self.assertFalse(any("password" in part.lower() for part in command))

    def test_run_backup_writes_one_plain_dump_file(self) -> None:
        settings = self.DummySettings()

        def FakeRun(command, **kwargs):
            output = Path(command[command.index("--result-file") + 1])
            self.assertTrue(output.is_file())
            self.WriteText(output, self.DumpText())
            self.assertEqual(kwargs["env"]["MYSQL_PWD"], settings.password)
            return mock.Mock()

        with tempfile.TemporaryDirectory() as temp_dir:
            backup_root = Path(temp_dir) / "db-backups"
            with (
                mock.patch.object(dbtool, "DatabaseExists", return_value=True),
                mock.patch.object(dbtool, "FindDumpTool", return_value="mariadb-dump"),
                mock.patch.object(dbtool.subprocess, "run", side_effect=FakeRun),
            ):
                dump = dbtool.RunBackup(settings, backup_root, "20260624_120000")

            self.assertEqual(dump, backup_root / "testdb_20260624_120000.sql")
            self.assertEqual(list(backup_root.iterdir()), [dump])
            self.assertTrue(dump.is_file())

    def test_run_backup_refuses_to_overwrite_existing_dump(self) -> None:
        settings = self.DummySettings()
        with tempfile.TemporaryDirectory() as temp_dir:
            backup_root = Path(temp_dir)
            existing = backup_root / "testdb_20260624_120000.sql"
            self.WriteText(existing, self.DumpText())
            with (
                mock.patch.object(dbtool, "DatabaseExists", return_value=True),
                mock.patch.object(dbtool, "FindDumpTool", return_value="mariadb-dump"),
                mock.patch.object(dbtool.subprocess, "run") as run,
            ):
                with self.assertRaisesRegex(
                    database.DbToolError,
                    f"backup already exists: {re.escape(str(existing))}",
                ):
                    dbtool.RunBackup(settings, backup_root, "20260624_120000")

            run.assert_not_called()

    def test_run_backup_directory_failure_is_dbtool_error(self) -> None:
        settings = self.DummySettings()
        with tempfile.TemporaryDirectory() as temp_dir:
            backup_root = Path(temp_dir) / "not-a-directory"
            self.WriteText(backup_root, "occupied")
            with (
                mock.patch.object(dbtool, "DatabaseExists", return_value=True),
                mock.patch.object(dbtool, "FindDumpTool", return_value="mariadb-dump"),
            ):
                with self.assertRaisesRegex(
                    database.DbToolError, "failed to create backup directory"
                ):
                    dbtool.RunBackup(settings, backup_root, "20260624_120000")

    def test_run_backup_dump_tool_failure_names_incomplete_dump(self) -> None:
        settings = self.DummySettings()

        def FakeRun(command, **_kwargs):
            output = Path(command[command.index("--result-file") + 1])
            self.WriteText(output, "CREATE TABLE `accounts` (id int);\n")
            raise dbtool.subprocess.CalledProcessError(
                2, command, stderr="lost connection"
            )

        with tempfile.TemporaryDirectory() as temp_dir:
            backup_root = Path(temp_dir)
            partial = backup_root / "testdb_20260624_120000.sql"
            with (
                mock.patch.object(dbtool, "DatabaseExists", return_value=True),
                mock.patch.object(dbtool, "FindDumpTool", return_value="mariadb-dump"),
                mock.patch.object(dbtool.subprocess, "run", side_effect=FakeRun),
            ):
                with self.assertRaisesRegex(
                    database.DbToolError,
                    "lost connection.*"
                    f"incomplete dump left at {re.escape(str(partial))}",
                ):
                    dbtool.RunBackup(settings, backup_root, "20260624_120000")

            self.assertTrue(partial.is_file())

    def test_run_backup_without_trailer_names_incomplete_dump(self) -> None:
        settings = self.DummySettings()

        def FakeRun(command, **_kwargs):
            output = Path(command[command.index("--result-file") + 1])
            self.WriteText(output, "CREATE TABLE `accounts` (id int);\n")
            return mock.Mock()

        with tempfile.TemporaryDirectory() as temp_dir:
            backup_root = Path(temp_dir)
            partial = backup_root / "testdb_20260624_120000.sql"
            with (
                mock.patch.object(dbtool, "DatabaseExists", return_value=True),
                mock.patch.object(dbtool, "FindDumpTool", return_value="mariadb-dump"),
                mock.patch.object(dbtool.subprocess, "run", side_effect=FakeRun),
            ):
                with self.assertRaisesRegex(
                    database.DbToolError,
                    "no completion trailer.*"
                    f"incomplete dump left at {re.escape(str(partial))}",
                ):
                    dbtool.RunBackup(settings, backup_root, "20260624_120000")

            self.assertTrue(partial.is_file())

    def test_inspection_reports_ordered_schema_states_without_writers(self) -> None:
        settings = self.DummySettings()
        cases = (
            (0, [], [], [], "empty", "setup --if-empty"),
            (1, ["servers"], ["zones"], ["later"], "partial", "verified backup"),
            (2, [], ["zones"], ["later"], "incomplete", "refresh"),
            (9, [], [], ["pending change"], "migration pending", "refresh"),
            (9, [], [], [], "ready within check scope", "launch"),
        )
        for count, anchors, missing, pending, state, action in cases:
            with self.subTest(state=state), contextlib.ExitStack() as stack:
                writers = [
                    stack.enter_context(mock.patch.object(dbtool, name))
                    for name in (
                        "CreateDatabase",
                        "ApplySqlFiles",
                        "RunAllMigrations",
                        "RefreshDatabase",
                        "RunBackup",
                        "CreateAccount",
                        "ReconcileDatabase",
                    )
                ]
                stack.enter_context(
                    mock.patch.object(
                        dbtool, "LoadDatabaseSettings", return_value=settings
                    )
                )
                stack.enter_context(mock.patch.object(dbtool, "ImportMariaDb"))
                connection = self.FakeConnection()
                stack.enter_context(
                    mock.patch.object(dbtool, "Connect", return_value=connection)
                )
                stack.enter_context(
                    mock.patch.object(dbtool, "DatabaseExists", return_value=True)
                )
                stack.enter_context(
                    mock.patch.object(dbtool, "CountTables", return_value=count)
                )
                anchor_query = stack.enter_context(
                    mock.patch.object(dbtool, "MissingTables", return_value=anchors)
                )
                required = stack.enter_context(
                    mock.patch.object(
                        dbtool, "MissingRequiredTables", return_value=missing
                    )
                )
                predicates = stack.enter_context(
                    mock.patch.object(dbtool, "PendingMigrations", return_value=pending)
                )
                stack.enter_context(
                    mock.patch.object(dbtool, "FindSqlFiles", return_value=[])
                )
                preflight = stack.enter_context(
                    mock.patch.object(dbtool, "ValidateRefreshTableProtection")
                )
                result = dbtool.InspectDatabase()
                self.assertEqual(result.state, state)
                self.assertIn(action, result.next_action)
                self.assertTrue(connection.closed)
                for writer in writers:
                    writer.assert_not_called()
                if count == 0:
                    anchor_query.assert_not_called()
                if count == 0 or anchors:
                    required.assert_not_called()
                if count == 0 or anchors or missing:
                    predicates.assert_not_called()
                if missing and not anchors and count:
                    preflight.assert_called_once_with([])

    def test_inspection_distinguishes_absence_access_and_unknown_errors(self) -> None:
        settings = database.DatabaseSettings(
            "localhost", 3306, "fixture-login", "fixture-secret", "testdb"
        )
        for number, state in (
            (1049, "absent"),
            (2003, "unreachable"),
            (1045, "authentication failed"),
            (1044, "inspection denied"),
            (1142, "inspection denied"),
            (9999, "inspection failed"),
        ):
            with self.subTest(number=number):
                cause = RuntimeError("connector detail with fixture-secret")
                cause.errno = number
                error = database.DbToolError(str(cause))
                error.__cause__ = cause
                with (
                    mock.patch.object(
                        dbtool, "LoadDatabaseSettings", return_value=settings
                    ),
                    mock.patch.object(dbtool, "ImportMariaDb"),
                    mock.patch.object(dbtool, "Connect", side_effect=error),
                    mock.patch.object(dbtool, "CountTables") as count,
                    mock.patch.object(dbtool, "PendingMigrations") as predicates,
                ):
                    result = dbtool.InspectDatabase()
                self.assertEqual(result.state, state)
                self.assertNotIn("fixture-secret", result.cause)
                self.assertIn("connector detail", result.cause)
                count.assert_not_called()
                predicates.assert_not_called()
                if number == 9999:
                    self.assertIn("unknown", result.cause)

    def test_inspection_configuration_and_prerequisite_stop_before_connect(
        self,
    ) -> None:
        for failing in ("LoadDatabaseSettings", "ImportMariaDb"):
            with self.subTest(failing=failing), contextlib.ExitStack() as stack:
                stack.enter_context(
                    mock.patch.object(
                        dbtool,
                        "LoadDatabaseSettings",
                        return_value=self.DummySettings(),
                    )
                )
                stack.enter_context(mock.patch.object(dbtool, "ImportMariaDb"))
                stack.enter_context(
                    mock.patch.dict(
                        dbtool.os.environ,
                        {"BAHAMUT_NETWORK_SQL_PASSWORD": "fixture-secret"},
                    )
                )
                stack.enter_context(
                    mock.patch.object(
                        dbtool,
                        failing,
                        side_effect=database.DbToolError(
                            "required setting/package missing fixture-secret"
                        ),
                    )
                )
                connect = stack.enter_context(mock.patch.object(dbtool, "Connect"))
                result = dbtool.InspectDatabase()
                self.assertEqual(result.state, "configuration/prerequisite error")
                self.assertIn("required setting/package", result.cause)
                self.assertNotIn("fixture-secret", result.cause)
                connect.assert_not_called()

    def test_inspection_hidden_schema_is_not_absent_or_empty(self) -> None:
        with (
            mock.patch.object(
                dbtool, "LoadDatabaseSettings", return_value=self.DummySettings()
            ),
            mock.patch.object(dbtool, "ImportMariaDb"),
            mock.patch.object(dbtool, "Connect", return_value=self.FakeConnection()),
            mock.patch.object(dbtool, "DatabaseExists", return_value=False),
            mock.patch.object(dbtool, "CountTables") as count,
        ):
            result = dbtool.InspectDatabase()
        self.assertEqual(result.state, "inspection denied")
        count.assert_not_called()

    def test_incomplete_inspection_requires_refresh_preservation_preflight(
        self,
    ) -> None:
        with (
            mock.patch.object(
                dbtool, "LoadDatabaseSettings", return_value=self.DummySettings()
            ),
            mock.patch.object(dbtool, "ImportMariaDb"),
            mock.patch.object(dbtool, "Connect", return_value=self.FakeConnection()),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(dbtool, "CountTables", return_value=2),
            mock.patch.object(dbtool, "MissingTables", return_value=[]),
            mock.patch.object(dbtool, "MissingRequiredTables", return_value=["zones"]),
            mock.patch.object(dbtool, "FindSqlFiles", return_value=[]),
            mock.patch.object(
                dbtool,
                "ValidateRefreshTableProtection",
                side_effect=database.DbToolError("protected accounts has seed rows"),
            ),
            mock.patch.object(dbtool, "PendingMigrations") as predicates,
        ):
            result = dbtool.InspectDatabase()
        self.assertEqual(result.state, "inspection conflict")
        self.assertIn("protected accounts", result.cause)
        self.assertNotIn("reset", result.next_action)
        predicates.assert_not_called()

    def test_pending_inspection_calls_real_predicates_and_never_migrate(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "001_pending.py"
            self.WriteText(
                path,
                "def migration_name():\n    return 'pending fixture'\n"
                "def check_preconditions(cur):\n    cur.execute('SELECT 1')\n    return True\n"
                "def needs_to_run(cur):\n    cur.execute('SHOW TABLES')\n    return True\n"
                "def migrate(cur, db):\n    raise AssertionError('inspection invoked a writer')\n",
            )
            cursor = mock.Mock()
            connection = mock.Mock()
            connection.cursor.return_value = cursor
            with mock.patch.object(dbtool, "Connect", return_value=connection):
                pending = dbtool.PendingMigrations(
                    self.DummySettings(), Path(temp_dir), quiet=True
                )
            self.assertEqual(pending, ["pending fixture"])
            self.assertEqual(
                cursor.execute.call_args_list,
                [mock.call("SELECT 1"), mock.call("SHOW TABLES")],
            )
            connection.commit.assert_not_called()
            connection.rollback.assert_not_called()
            connection.close.assert_called_once()

    def test_pending_inspection_preserves_conflict_name_and_row_cause(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "001_conflict.py"
            self.WriteText(
                path,
                "def migration_name():\n    return 'conflict fixture'\n"
                "def check_preconditions(cur):\n    return True\n"
                "def needs_to_run(cur):\n    raise RuntimeError('conflicting actorclass id=7')\n"
                "def migrate(cur, db):\n    raise AssertionError('inspection invoked a writer')\n",
            )
            with mock.patch.object(
                dbtool, "Connect", return_value=self.FakeConnection()
            ):
                with self.assertRaisesRegex(
                    dbtool.MigrationInspectionError, "001_conflict.py.*actorclass id=7"
                ) as raised:
                    dbtool.PendingMigrations(
                        self.DummySettings(), Path(temp_dir), quiet=True
                    )
            with (
                mock.patch.object(
                    dbtool, "LoadDatabaseSettings", return_value=self.DummySettings()
                ),
                mock.patch.object(dbtool, "ImportMariaDb"),
                mock.patch.object(
                    dbtool, "Connect", return_value=self.FakeConnection()
                ),
                mock.patch.object(dbtool, "DatabaseExists", return_value=True),
                mock.patch.object(dbtool, "CountTables", return_value=9),
                mock.patch.object(dbtool, "MissingTables", return_value=[]),
                mock.patch.object(dbtool, "MissingRequiredTables", return_value=[]),
                mock.patch.object(
                    dbtool, "PendingMigrations", side_effect=raised.exception
                ),
            ):
                result = dbtool.InspectDatabase()
            self.assertEqual(result.state, "inspection conflict")
            self.assertIn("001_conflict.py", result.cause)
            self.assertIn("actorclass id=7", result.cause)

    def test_check_prints_masked_inspection_with_no_prompts(self) -> None:
        settings = database.DatabaseSettings(
            "localhost", 3306, "fixture-login", "fixture-secret", "testdb"
        )
        result = dbtool.DatabaseInspection(
            settings,
            "ready within check scope",
            "predicates complete",
            "python tools/dbtool.py launch",
        )
        check_output = io.StringIO()
        with (
            mock.patch.object(dbtool, "InspectDatabase", return_value=result),
            mock.patch("builtins.input", side_effect=AssertionError("check prompted")),
        ):
            with contextlib.redirect_stdout(check_output):
                self.assertEqual(dbtool.CommandCheck(argparse.Namespace()), 0)
        self.assertNotIn("fixture-secret", check_output.getvalue())
        self.assertIn("fixture-login", check_output.getvalue())
        self.assertIn("password=<set>", check_output.getvalue())

    def test_build_defender_exclusions_paths_and_processes(self) -> None:
        paths, processes = dbtool.BuildDefenderExclusions()

        self.assertIn(dbtool.REPO_ROOT, paths)
        self.assertEqual(
            set(processes), {f"{name}.exe" for name in dbtool.SERVICE_NAMES}
        )
        self.assertEqual(len(processes), 4)
        self.assertFalse(any("-" in process for process in processes))

    def test_probe_lan_address_returns_local_address(self) -> None:
        class _FakeSocket:
            def connect(self, address) -> None:
                return None

            def getsockname(self):
                return ("192.168.1.42", 51000)

            def close(self) -> None:
                return None

            def __enter__(self):
                return self

            def __exit__(self, *exc) -> bool:
                return False

        with mock.patch.object(dbtool.socket, "socket", return_value=_FakeSocket()):
            self.assertEqual(dbtool.ProbeLanAddress(), "192.168.1.42")

    def test_probe_lan_address_returns_none_on_no_route(self) -> None:
        class _FailingSocket:
            def connect(self, address) -> None:
                raise OSError("no route to host")

            def close(self) -> None:
                return None

            def __enter__(self):
                return self

            def __exit__(self, *exc) -> bool:
                return False

        with mock.patch.object(dbtool.socket, "socket", return_value=_FailingSocket()):
            self.assertIsNone(dbtool.ProbeLanAddress())

    def test_command_show_lan_ip_reports_failure(self) -> None:
        with mock.patch.object(dbtool, "ProbeLanAddress", return_value=None):
            stdout = io.StringIO()
            with contextlib.redirect_stdout(stdout):
                result = dbtool.CommandShowLanIp(argparse.Namespace())
            self.assertEqual(result, 1)
            self.assertIn("Could not determine", stdout.getvalue())

    def test_discover_migration_files_missing_dir_returns_empty(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            files = dbtool.DiscoverMigrationFiles(Path(temp_dir) / "nope")
        self.assertEqual(files, [])

    def test_discover_migration_files_sorted_by_filename_and_skips_init(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            migrations_dir = Path(temp_dir)
            self.WriteMigrationModule(migrations_dir / "002_second.py", "second")
            self.WriteMigrationModule(migrations_dir / "001_first.py", "first")
            self.WriteText(migrations_dir / "__init__.py", '"""doc"""\n')

            files = dbtool.DiscoverMigrationFiles(migrations_dir)

        self.assertEqual(
            [file.name for file in files], ["001_first.py", "002_second.py"]
        )

    def test_discover_migration_files_rejects_bad_filename(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            migrations_dir = Path(temp_dir)
            self.WriteMigrationModule(migrations_dir / "not_numbered.py", "bad")

            with self.assertRaises(database.DbToolError):
                dbtool.DiscoverMigrationFiles(migrations_dir)

    def test_run_all_migrations_prints_clean_line_with_zero_modules(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            migrations_dir = Path(temp_dir)
            settings = self.DummySettings()

            stdout = io.StringIO()
            with contextlib.redirect_stdout(stdout):
                applied = dbtool.RunAllMigrations(settings, migrations_dir)

        self.assertEqual(applied, 0)
        self.assertIn("No migrations to run.", stdout.getvalue())

    def test_run_all_migrations_skips_on_failed_preconditions(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            migrations_dir = Path(temp_dir)
            self.WriteMigrationModule(
                migrations_dir / "001_skip.py", "skip_me", precondition=False
            )
            settings = self.DummySettings()

            with mock.patch.object(
                dbtool, "Connect", return_value=self.FakeConnection()
            ):
                applied = dbtool.RunAllMigrations(settings, migrations_dir)

        self.assertEqual(applied, 0)

    def test_run_all_migrations_skips_when_not_needed(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            migrations_dir = Path(temp_dir)
            self.WriteMigrationModule(
                migrations_dir / "001_noop.py", "already_done", needs_run=False
            )
            settings = self.DummySettings()

            with mock.patch.object(
                dbtool, "Connect", return_value=self.FakeConnection()
            ):
                applied = dbtool.RunAllMigrations(settings, migrations_dir)

        self.assertEqual(applied, 0)

    def test_run_all_migrations_runs_when_needed(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            migrations_dir = Path(temp_dir)
            self.WriteMigrationModule(migrations_dir / "001_run.py", "runs_once")
            settings = self.DummySettings()

            with mock.patch.object(
                dbtool, "Connect", return_value=self.FakeConnection()
            ):
                applied = dbtool.RunAllMigrations(settings, migrations_dir)

        self.assertEqual(applied, 1)

    def test_run_all_migrations_propagates_failure(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            migrations_dir = Path(temp_dir)
            self.WriteMigrationModule(
                migrations_dir / "001_boom.py", "boom", raise_error=True
            )
            settings = self.DummySettings()

            with mock.patch.object(
                dbtool, "Connect", return_value=self.FakeConnection()
            ):
                with self.assertRaisesRegex(database.DbToolError, "001_boom.py"):
                    dbtool.RunAllMigrations(settings, migrations_dir)

    def test_run_all_migrations_reports_import_time_failure_as_dbtoolerror(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            migrations_dir = Path(temp_dir)
            self.WriteText(
                migrations_dir / "001_broken.py",
                "raise RuntimeError('boom at import time')\n",
            )
            settings = self.DummySettings()

            with mock.patch.object(
                dbtool, "Connect", return_value=self.FakeConnection()
            ):
                with self.assertRaisesRegex(database.DbToolError, "001_broken.py"):
                    dbtool.RunAllMigrations(settings, migrations_dir)

    def test_repository_migrations_load_with_required_functions(self) -> None:
        files = dbtool.DiscoverMigrationFiles(REPO_ROOT / "tools" / "migrations")
        for path in files:
            module = dbtool.LoadMigrationModule(path)
            self.assertTrue(module.migration_name(), path.name)

    def test_history_bonus_migration_adds_the_column_once(self) -> None:
        path = (
            REPO_ROOT
            / "tools"
            / "migrations"
            / "001_add_regional_guildleve_history_bonus.py"
        )
        module = dbtool.LoadMigrationModule(path)

        class _Cursor:
            def __init__(self, columns: set[str]) -> None:
                self.columns = columns
                self.altered: list[str] = []
                self.row = None

            def execute(self, query: str, params=()) -> None:
                if query.startswith("ALTER TABLE"):
                    self.altered.append(query)
                    self.columns.add("history_bonus")
                    return
                if "information_schema.columns" in query:
                    self.row = (1,) if params[1] in self.columns else None
                else:
                    self.row = (1,)

            def fetchone(self):
                return self.row

        cursor = _Cursor({"reward_exp"})
        self.assertTrue(module.check_preconditions(cursor))
        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(len(cursor.altered), 1)
        self.assertIn("ADD COLUMN `history_bonus`", cursor.altered[0])
        self.assertIn("AFTER `reward_exp`", cursor.altered[0])
        self.assertFalse(module.needs_to_run(cursor))

        sql = (REPO_ROOT / "sql" / "chara_quest_guildleve_regional.sql").read_text(
            encoding="utf-8"
        )
        self.assertIn(
            "`history_bonus` tinyint unsigned NOT NULL DEFAULT 0 COMMENT "
            "'percent a history bonus leve adds to its reward'",
            sql,
        )

    def test_support_area_radius_migration_updates_only_seeded_rows_once(self) -> None:
        path = REPO_ROOT / "tools" / "migrations" / "002_player_support_area_radius.py"
        module = dbtool.LoadMigrationModule(path)
        ruling = dbtool.LoadMigrationModule(
            REPO_ROOT / "tools" / "migrations" / "011_ruled_area_radii.py"
        )

        class _Cursor:
            def __init__(self, radii: dict[int, int]) -> None:
                self.radii = radii
                self.row = None

            def execute(self, query: str, params=()) -> None:
                if query.startswith("UPDATE"):
                    radius, action_id, seeded = params
                    if self.radii.get(action_id) == seeded:
                        self.radii[action_id] = radius
                elif "information_schema" in query:
                    self.row = (1,)
                else:
                    action_id, seeded = params
                    self.row = (1,) if self.radii.get(action_id) == seeded else None

            def fetchone(self):
                return self.row

        sheet = dict.fromkeys((27226, 27227, 27237, 27238, 27239, 27348), 8)
        sheet.update(dict.fromkeys((29046, 29047), 8))
        radii = {action_id: seeded for action_id, seeded, _ in module.SEEDED_RADII}
        radii[27237] = 12
        cursor = _Cursor(radii)
        self.assertTrue(module.check_preconditions(cursor))
        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(cursor.radii.pop(27237), 12)
        self.assertEqual(cursor.radii, {k: v for k, v in sheet.items() if k != 27237})
        self.assertFalse(module.needs_to_run(cursor))

        sql = (REPO_ROOT / "sql" / "actions.sql").read_text(encoding="utf-8")
        for action_id, radius in sheet.items():
            row = next(
                line
                for line in sql.splitlines()
                if line.startswith(f"INSERT INTO `actions` VALUES ({action_id},")
            )
            ruled = {row_id: radius for row_id, _, radius in ruling.SEEDED_RADII}.get(
                action_id, radius
            )
            self.assertIn(f"@AOE_TYPE_CIRCLE, {ruled}, ", row)
        # A ruled radius equal to an earlier seed would leave this migration pending forever.
        earlier = {(row_id, seeded) for row_id, seeded, _ in module.SEEDED_RADII}
        final = {(row_id, radius) for row_id, _, radius in ruling.SEEDED_RADII}
        self.assertFalse(earlier & final)

    def test_action_animation_cast_time_migration_updates_old_rows_once(self) -> None:
        path = REPO_ROOT / "tools" / "migrations" / "004_action_animation_cast_time.py"
        module = dbtool.LoadMigrationModule(path)
        columns = {"cast_time": 31, "model_animation": 37, "battle_animation": 39}
        seeded = {}
        for line in (REPO_ROOT / "sql" / "actions.sql").read_text().splitlines():
            prefix = "INSERT INTO `actions` VALUES ("
            if line.startswith(prefix):
                row = line[len(prefix) : line.rindex(")")].split(", ")
                seeded[int(row[0])] = row
        for action_id, column, previous, value in module.CHANGES:
            self.assertEqual(int(seeded[action_id][columns[column]]), value)
            self.assertNotEqual(previous, value)

        class _Cursor:
            def __init__(self) -> None:
                self.rows = {
                    (action_id, column): previous
                    for action_id, column, previous, _ in module.CHANGES
                }
                self.updates = 0
                self.row = None

            def execute(self, query: str, params=()) -> None:
                column = next((c for c in columns if f"`{c}`" in query), None)
                if query.startswith("UPDATE"):
                    value, action_id, previous = params
                    if self.rows[(action_id, column)] == previous:
                        self.rows[(action_id, column)] = value
                        self.updates += 1
                    return
                if column is None:
                    self.row = (1,)
                    return
                action_id, previous = params
                self.row = (1,) if self.rows[(action_id, column)] == previous else None

            def fetchone(self):
                return self.row

        cursor = _Cursor()
        self.assertTrue(module.check_preconditions(cursor))
        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(cursor.updates, len(module.CHANGES))
        self.assertFalse(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(cursor.updates, len(module.CHANGES))

    def test_battle_trait_sheet_migration_updates_old_rows_once(self) -> None:
        path = REPO_ROOT / "tools" / "migrations" / "003_battle_traits_client_sheet.py"
        module = dbtool.LoadMigrationModule(path)
        seeded = {
            int(row[0]): {
                "level": int(row[3]),
                "modifier": int(row[4]),
                "bonus": int(row[5]),
            }
            for row in self.SeedRows(
                REPO_ROOT / "sql" / "battle_traits.sql", "battle_traits"
            )
        }
        for trait_id, column, previous, value in module.CHANGES:
            self.assertEqual(seeded[trait_id][column], value)
            self.assertNotEqual(previous, value)

        class _Cursor:
            def __init__(self) -> None:
                self.rows = {
                    (trait_id, column): previous
                    for trait_id, column, previous, _ in module.CHANGES
                }
                self.updates = 0
                self.row = None

            def execute(self, query: str, params=()) -> None:
                column = next(
                    (c for c in ("bonus", "level", "modifier") if f"`{c}`" in query),
                    None,
                )
                if query.startswith("UPDATE"):
                    value, trait_id, previous = params
                    if self.rows[(trait_id, column)] == previous:
                        self.rows[(trait_id, column)] = value
                        self.updates += 1
                    return
                if column is None:
                    self.row = (1,)
                    return
                trait_id, previous = params
                self.row = (1,) if self.rows[(trait_id, column)] == previous else None

            def fetchone(self):
                return self.row

        cursor = _Cursor()
        self.assertTrue(module.check_preconditions(cursor))
        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(cursor.updates, len(module.CHANGES))
        self.assertFalse(module.needs_to_run(cursor))

    def test_area_radius_and_mob_berserk_migration_runs_once(self) -> None:
        path = REPO_ROOT / "tools" / "migrations" / "006_area_radius_and_mob_berserk.py"
        module = dbtool.LoadMigrationModule(path)
        text = (REPO_ROOT / "sql" / "actions.sql").read_text(encoding="utf-8")
        circle = "@AOE_TYPE_CIRCLE"
        columns = {
            "action_type": 3,
            "aoe_range": 18,
            "status_id": 27,
            "status_duration": 28,
            "status_chance": 29,
        }
        for action_id, column, previous, value in module.CHANGES:
            row = next(
                line
                for line in text.splitlines()
                if line.startswith(f"INSERT INTO `actions` VALUES ({action_id},")
            )
            fields = row.replace(circle, "1").split("VALUES (")[1].split(", ")
            self.assertEqual(int(fields[columns[column]]), value)
            self.assertNotEqual(previous, value)
        status = next(
            row
            for row in self.SeedRows(
                REPO_ROOT / "sql" / "status_effects.sql", "status_effects"
            )
            if int(row[0]) == 223160
        )
        self.assertEqual([int(field) for field in status[2:]], list(module.BERSERK[2:]))

        class _Cursor:
            def __init__(self) -> None:
                self.rows = {
                    (action_id, column): previous
                    for action_id, column, previous, _ in module.CHANGES
                }
                self.statuses = []
                self.row = None

            def execute(self, query: str, params=()) -> None:
                column = next((c for c in columns if f"`{c}`" in query), None)
                if query.startswith("UPDATE"):
                    value, action_id, previous = params
                    if self.rows[(action_id, column)] == previous:
                        self.rows[(action_id, column)] = value
                elif query.startswith("INSERT"):
                    self.statuses.append(params)
                elif "information_schema" in query:
                    self.row = (1,)
                elif column is None:
                    self.row = (1,) if self.statuses else None
                else:
                    action_id, previous = params
                    self.row = (
                        (1,) if self.rows[(action_id, column)] == previous else None
                    )

            def fetchone(self):
                return self.row

        cursor = _Cursor()
        self.assertTrue(module.check_preconditions(cursor))
        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(
            cursor.rows,
            {(i, column): value for i, column, _, value in module.CHANGES},
        )
        self.assertEqual(cursor.statuses, [module.BERSERK])
        self.assertFalse(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(len(cursor.statuses), 1)

    def test_company_manual_status_migration_runs_once(self) -> None:
        path = REPO_ROOT / "tools" / "migrations" / "007_company_manual_statuses.py"
        module = dbtool.LoadMigrationModule(path)
        row = next(
            line
            for line in (REPO_ROOT / "sql" / "actions.sql")
            .read_text(encoding="utf-8")
            .splitlines()
            if line.startswith(f"INSERT INTO `actions` VALUES ({module.ACTION_ID},")
        )
        fields = row.replace("@AOE_TYPE_NONE", "0").split("VALUES (")[1].split(", ")
        self.assertEqual(int(fields[27]), module.STATUS)
        seeded = {
            int(seed[0]): [int(field) for field in seed[2:]]
            for seed in self.SeedRows(
                REPO_ROOT / "sql" / "status_effects.sql", "status_effects"
            )
        }
        for status in module.STATUS_ROWS:
            self.assertEqual(seeded[status[0]], list(status[2:]))

        class _Cursor:
            def __init__(self) -> None:
                self.action_status = module.PREVIOUS_STATUS
                self.statuses = []
                self.row = None

            def execute(self, query: str, params=()) -> None:
                if "information_schema" in query:
                    self.row = (1,)
                elif query.startswith("UPDATE"):
                    value, _, previous = params
                    if self.action_status == previous:
                        self.action_status = value
                elif query.startswith("INSERT"):
                    self.statuses.append(params)
                elif "`status_id`" in query:
                    self.row = (1,) if self.action_status == params[1] else None
                else:
                    held = any(status[0] == params[0] for status in self.statuses)
                    self.row = (1,) if held else None

            def fetchone(self):
                return self.row

        cursor = _Cursor()
        self.assertTrue(module.check_preconditions(cursor))
        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(cursor.action_status, module.STATUS)
        self.assertEqual(cursor.statuses, list(module.STATUS_ROWS))
        self.assertFalse(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(len(cursor.statuses), 2)

    def test_shell_wide_volley_radius_migration_updates_only_seeded_rows_once(
        self,
    ) -> None:
        path = (
            REPO_ROOT / "tools" / "migrations" / "010_shell_wide_volley_area_radius.py"
        )
        module = dbtool.LoadMigrationModule(path)

        class _Cursor:
            def __init__(self, radii: dict[int, int]) -> None:
                self.radii = radii
                self.row = None

            def execute(self, query: str, params=()) -> None:
                if query.startswith("UPDATE"):
                    radius, action_id, seeded = params
                    if self.radii.get(action_id) == seeded:
                        self.radii[action_id] = radius
                elif "information_schema" in query:
                    self.row = (1,)
                else:
                    action_id, seeded = params
                    self.row = (1,) if self.radii.get(action_id) == seeded else None

            def fetchone(self):
                return self.row

        radii = {action_id: seeded for action_id, seeded, _ in module.SEEDED_RADII}
        radii[29021] = 12
        cursor = _Cursor(radii)
        self.assertTrue(module.check_preconditions(cursor))
        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(cursor.radii.pop(29021), 12)
        self.assertEqual(set(cursor.radii.values()), {5})
        self.assertFalse(module.needs_to_run(cursor))

        sql = (REPO_ROOT / "sql" / "actions.sql").read_text(encoding="utf-8")
        for action_id, _, radius in module.SEEDED_RADII:
            row = next(
                line
                for line in sql.splitlines()
                if line.startswith(f"INSERT INTO `actions` VALUES ({action_id},")
            )
            self.assertIn(f"@AOE_TYPE_CIRCLE, {radius}, ", row)

    def test_ruled_area_radius_migration_updates_only_seeded_rows_once(self) -> None:
        path = REPO_ROOT / "tools" / "migrations" / "011_ruled_area_radii.py"
        module = dbtool.LoadMigrationModule(path)

        class _Cursor:
            def __init__(self, radii: dict[int, int]) -> None:
                self.radii = radii
                self.row = None

            def execute(self, query: str, params=()) -> None:
                if query.startswith("UPDATE"):
                    radius, action_id, seeded = params
                    if self.radii.get(action_id) == seeded:
                        self.radii[action_id] = radius
                elif "information_schema" in query:
                    self.row = (1,)
                else:
                    action_id, seeded = params
                    self.row = (1,) if self.radii.get(action_id) == seeded else None

            def fetchone(self):
                return self.row

        ruled = {
            27351: 20,
            27348: 20,
            29015: 20,
            29016: 20,
            29017: 20,
            29046: 20,
            29047: 20,
            27226: 5,
            27310: 5,
            27318: 5,
            27230: 5,
        }
        self.assertEqual({i: r for i, _, r in module.SEEDED_RADII}, ruled)
        radii = {action_id: seeded for action_id, seeded, _ in module.SEEDED_RADII}
        radii[27230] = 12
        cursor = _Cursor(radii)
        self.assertTrue(module.check_preconditions(cursor))
        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(cursor.radii.pop(27230), 12)
        self.assertEqual(cursor.radii, {k: v for k, v in ruled.items() if k != 27230})
        self.assertFalse(module.needs_to_run(cursor))

        sql = (REPO_ROOT / "sql" / "actions.sql").read_text(encoding="utf-8")
        for action_id, radius in ruled.items():
            row = next(
                line
                for line in sql.splitlines()
                if line.startswith(f"INSERT INTO `actions` VALUES ({action_id},")
            )
            self.assertIn(f"@AOE_TYPE_CIRCLE, {radius}, ", row)

    def test_client_command_and_status_loss_migration_matches_the_seeds(self) -> None:
        module = dbtool.LoadMigrationModule(
            REPO_ROOT
            / "tools"
            / "migrations"
            / "012_client_command_area_and_status_loss.py"
        )
        actions = (REPO_ROOT / "sql" / "actions.sql").read_text(encoding="utf-8")
        statuses = (REPO_ROOT / "sql" / "status_effects.sql").read_text(
            encoding="utf-8"
        )

        self.assertIn(
            "31, 17152, 0, 8, 0, 0, 10, 2, @AOE_TYPE_CIRCLE, 8, 0, 0, 0, 1, 550,",
            actions,
        )
        self.assertIn("53, 49213, 0, 20,", actions)
        for status_id, _, flags in module.STATUS_FLAGS:
            row = re.search(rf"VALUES \({status_id}, '[^']+', (\d+),", statuses)
            self.assertEqual(int(row.group(1)), flags, status_id)
            self.assertEqual(bool(flags & 256), status_id != 223244, status_id)

        database = sqlite3.connect(":memory:")
        database.execute(
            "CREATE TABLE actions (id INTEGER, main_target INTEGER, `range` INTEGER,"
            " aoe_target INTEGER, valid_target INTEGER)"
        )
        database.execute("CREATE TABLE status_effects (id INTEGER, flags INTEGER)")
        database.execute("INSERT INTO actions VALUES (27309, 768, 20, 0, 17152)")
        database.execute("INSERT INTO actions VALUES (27351, 53, 20, 0, 49205)")
        for status_id, seeded, _ in module.STATUS_FLAGS:
            database.execute(
                "INSERT INTO status_effects VALUES (?, ?)", (status_id, seeded)
            )
        database.execute("UPDATE status_effects SET flags = 7 WHERE id = 223253")
        cursor = database.cursor()

        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertFalse(module.needs_to_run(cursor))
        self.assertEqual(
            database.execute("SELECT * FROM actions ORDER BY id").fetchall(),
            [(27309, 31, 8, 1, 17152), (27351, 53, 20, 0, 49213)],
        )
        expected = {status_id: flags for status_id, _, flags in module.STATUS_FLAGS}
        expected[223253] = 7
        self.assertEqual(
            dict(database.execute("SELECT * FROM status_effects")), expected
        )

    def test_load_migration_module_requires_all_four_functions(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "001_partial.py"
            self.WriteText(path, "def migration_name():\n    return 'partial'\n")

            with self.assertRaises(database.DbToolError):
                dbtool.LoadMigrationModule(path)

    def test_command_migrate_dispatches_when_database_exists(self) -> None:
        settings = self.DummySettings()
        calls = {"ran": False}

        def FakeRunAllMigrations(settings_arg, migrations_dir=dbtool.MIGRATIONS_DIR):
            calls["ran"] = True
            return 0

        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(dbtool, "RunAllMigrations", FakeRunAllMigrations),
        ):
            result = dbtool.CommandMigrate(argparse.Namespace())

        self.assertEqual(result, 0)
        self.assertTrue(calls["ran"])

    def test_command_migrate_refuses_missing_database(self) -> None:
        settings = self.DummySettings()

        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "DatabaseExists", return_value=False),
        ):
            with self.assertRaises(database.DbToolError):
                dbtool.CommandMigrate(argparse.Namespace())

    def test_command_setup_never_calls_migration_runner(self) -> None:
        settings = self.DummySettings()
        spy_calls: list[tuple] = []

        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(dbtool, "DatabaseExists", return_value=False),
            mock.patch.object(dbtool, "CreateDatabase", return_value=None),
            mock.patch.object(dbtool, "CountTables", return_value=0),
            mock.patch.object(dbtool, "ApplySqlFiles", return_value=None),
            mock.patch.object(dbtool, "MissingRequiredTables", return_value=[]),
            mock.patch.object(
                dbtool,
                "RunAllMigrations",
                side_effect=lambda *a, **k: spy_calls.append((a, k)),
            ),
        ):
            result = dbtool.CommandSetup(
                argparse.Namespace(force=True, if_empty=False, backup=False)
            )

        self.assertEqual(result, 0)
        self.assertEqual(spy_calls, [])

    def test_command_setup_if_empty_leaves_older_schema_alone(self) -> None:
        # A database from an earlier release has the anchors but lacks tables
        # the current tree adds; that is refresh's job, not a partial seed.
        settings = self.DummySettings()
        applied: list[object] = []

        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(dbtool, "CountTables", return_value=70),
            mock.patch.object(dbtool, "SchemaAnchorsPresent", return_value=True),
            mock.patch.object(
                dbtool, "MissingRequiredTables", return_value=["exp_level_growth"]
            ),
            mock.patch.object(
                dbtool, "ApplySqlFiles", side_effect=lambda *a: applied.append(a)
            ),
        ):
            result = dbtool.CommandSetup(
                argparse.Namespace(force=False, if_empty=True, backup=False)
            )

        self.assertEqual(result, 0)
        self.assertEqual(applied, [])

    def test_command_setup_if_empty_rejects_tables_without_anchors(self) -> None:
        settings = self.DummySettings()

        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(dbtool, "CountTables", return_value=3),
            mock.patch.object(dbtool, "SchemaAnchorsPresent", return_value=False),
            mock.patch.object(dbtool, "ApplySqlFiles", return_value=None),
        ):
            with self.assertRaisesRegex(database.DbToolError, "partially initialized"):
                dbtool.CommandSetup(
                    argparse.Namespace(force=False, if_empty=True, backup=False)
                )

    def test_command_setup_if_empty_seeds_empty_database(self) -> None:
        settings = self.DummySettings()
        applied: list[object] = []

        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(dbtool, "CountTables", return_value=0),
            mock.patch.object(dbtool, "SchemaAnchorsPresent", return_value=False),
            mock.patch.object(dbtool, "MissingRequiredTables", return_value=[]),
            mock.patch.object(
                dbtool, "ApplySqlFiles", side_effect=lambda *a: applied.append(a)
            ),
        ):
            result = dbtool.CommandSetup(
                argparse.Namespace(force=False, if_empty=True, backup=False)
            )

        self.assertEqual(result, 0)
        self.assertEqual(len(applied), 1)

    def test_update_preflights_then_migrates_before_and_after_protected_apply(self):
        settings = self.DummySettings()
        order = []
        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(dbtool, "CountTables", return_value=1),
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(
                dbtool,
                "ValidateRefreshTableProtection",
                side_effect=lambda files: order.append("preflight"),
            ),
            mock.patch.object(
                dbtool,
                "RunAllMigrations",
                side_effect=lambda settings: order.append("migrate") or 0,
            ),
            mock.patch.object(
                dbtool,
                "ApplySqlFiles",
                side_effect=lambda settings, files, **kwargs: order.append(kwargs),
            ),
        ):
            self.assertEqual(
                dbtool.CommandUpdate(argparse.Namespace(force=True, backup=False)), 0
            )
        self.assertEqual(
            order, ["preflight", "migrate", {"preserve_player_data": True}, "migrate"]
        )

    def test_update_refuses_protected_seed_rows_before_any_mutation(self):
        settings = self.DummySettings()
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "chara_guildleve_allowance.sql"
            self.WriteText(
                path,
                "CREATE TABLE chara_guildleve_allowance (character_id int); INSERT INTO chara_guildleve_allowance VALUES (1);",
            )
            with (
                mock.patch.object(
                    dbtool, "LoadDatabaseSettings", return_value=settings
                ),
                mock.patch.object(dbtool, "DatabaseExists", return_value=True),
                mock.patch.object(dbtool, "CountTables", return_value=1),
                mock.patch.object(dbtool, "AllSqlFiles", return_value=[path]),
                mock.patch.object(dbtool, "RunAllMigrations") as migrate,
                mock.patch.object(dbtool, "ApplySqlFiles") as apply,
            ):
                with self.assertRaisesRegex(
                    database.DbToolError, "protected-list says keep"
                ):
                    dbtool.CommandUpdate(argparse.Namespace(force=True, backup=False))
            migrate.assert_not_called()
            apply.assert_not_called()

    def test_update_apply_skips_protected_drop_and_keeps_content_drop(self):
        statements = []

        class Cursor:
            def execute(self, statement):
                statements.append(statement)

        class Connection:
            def cursor(self):
                return Cursor()

            def commit(self):
                pass

            def close(self):
                pass

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            player, content = root / "chara.sql", root / "zones.sql"
            armoire = root / "chara_armoire.sql"
            self.WriteText(
                player,
                "DROP TABLE IF EXISTS chara; CREATE TABLE IF NOT EXISTS chara (id int);",
            )
            self.WriteText(
                content,
                "DROP TABLE IF EXISTS zones; CREATE TABLE IF NOT EXISTS zones (id int); INSERT INTO zones VALUES (1);",
            )
            self.WriteText(
                armoire,
                "DROP TABLE IF EXISTS chara_armoire; CREATE TABLE IF NOT EXISTS chara_armoire (character_id int, item_id int);",
            )
            with (
                mock.patch.object(dbtool, "REPO_ROOT", root),
                mock.patch.object(dbtool, "ImportMariaDb"),
                mock.patch.object(dbtool, "Connect", return_value=Connection()),
            ):
                dbtool.ApplySqlFiles(
                    self.DummySettings(),
                    [player, content, armoire],
                    preserve_player_data=True,
                )
        self.assertNotIn("DROP TABLE IF EXISTS chara", statements)
        self.assertNotIn("DROP TABLE IF EXISTS chara_armoire", statements)
        self.assertIn(
            "CREATE TABLE IF NOT EXISTS chara_armoire (character_id int, item_id int)",
            statements,
        )
        self.assertIn("CREATE TABLE IF NOT EXISTS chara (id int)", statements)
        self.assertIn("DROP TABLE IF EXISTS zones", statements)

    def test_guildleve_state_files_are_protected_and_have_no_seed_rows(self):
        for table in (
            "chara_faction_credits",
            "chara_guildleve_allowance",
            "chara_guildleve_offer",
            "chara_guildleve_offer_cycle",
            "chara_quest_guildleve_local",
            "chara_quest_guildleve_local_crafts",
            "chara_quest_guildleve_local_appraisals",
            "chara_quest_guildleve_local_terminals",
            "chara_quest_guildleve_gather_action",
            "chara_quest_guildleve_regional",
            "chara_quest_guildleve_evidence",
            "chara_quest_guildleve_history",
            "chara_quest_guildleve_item_acquisition",
        ):
            self.assertIn(table, dbtool.PROTECTED_SEED_TABLES)
            with self.assertRaisesRegex(database.DbToolError, "protected"):
                dbtool.ResolveSeedFiles([table])
        dbtool.ValidateRefreshTableProtection(dbtool.FindSqlFiles())

    def test_command_update_backup_flag_uses_canonical_backup_runner(self) -> None:
        settings = self.DummySettings()
        dump = dbtool.REPO_ROOT / "db-backups" / "testdb_update.sql"
        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(dbtool, "CountTables", return_value=3),
            mock.patch.object(dbtool, "RunBackup", return_value=dump) as backup,
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(dbtool, "ApplySqlFiles"),
            mock.patch.object(dbtool, "RunAllMigrations", return_value=0),
        ):
            result = dbtool.CommandUpdate(argparse.Namespace(force=True, backup=True))

        self.assertEqual(result, 0)
        backup.assert_called_once_with(settings)

    def test_command_setup_backup_flag_uses_canonical_backup_runner(self) -> None:
        settings = self.DummySettings()
        dump = dbtool.REPO_ROOT / "db-backups" / "testdb_setup.sql"
        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(dbtool, "CountTables", return_value=3),
            mock.patch.object(dbtool, "RunBackup", return_value=dump) as backup,
            mock.patch.object(dbtool, "ApplySqlFiles"),
            mock.patch.object(dbtool, "MissingRequiredTables", return_value=[]),
        ):
            result = dbtool.CommandSetup(
                argparse.Namespace(force=True, if_empty=False, backup=True)
            )

        self.assertEqual(result, 0)
        backup.assert_called_once_with(settings)

    def test_reset_parser_defaults_to_backup_and_accepts_no_backup(self) -> None:
        parser = dbtool.BuildParser()
        self.assertFalse(parser.parse_args(["reset"]).no_backup)
        self.assertTrue(parser.parse_args(["reset", "--no-backup"]).no_backup)

    def test_schema_anchor_tables_are_required(self) -> None:
        for table in dbtool.SCHEMA_ANCHOR_TABLES:
            self.assertIn(table, dbtool.REQUIRED_SCHEMA_TABLES)

    def test_reconcile_runs_migrations_before_and_after_the_tree(self) -> None:
        settings = self.DummySettings()
        order: list[str] = []

        with (
            mock.patch.object(
                dbtool,
                "RunAllMigrations",
                side_effect=lambda *a, **k: order.append("migrate") or 0,
            ),
            mock.patch.object(
                dbtool,
                "RefreshDatabase",
                side_effect=lambda *a: order.append("tree") or (1, 1),
            ),
            mock.patch.object(dbtool, "MissingRequiredTables", return_value=[]),
        ):
            dbtool.ReconcileDatabase(settings)

        self.assertEqual(order, ["migrate", "tree", "migrate"])

    def test_command_refresh_reconciles_existing_database(self) -> None:
        settings = self.DummySettings()
        reconciled: list[object] = []

        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(
                dbtool, "ReconcileDatabase", side_effect=lambda s: reconciled.append(s)
            ),
        ):
            result = dbtool.CommandRefresh(argparse.Namespace())

        self.assertEqual(result, 0)
        self.assertEqual(reconciled, [settings])

    def test_reconcile_fails_when_required_tables_still_missing(self) -> None:
        settings = self.DummySettings()

        with (
            mock.patch.object(dbtool, "RunAllMigrations", return_value=0),
            mock.patch.object(dbtool, "RefreshDatabase", return_value=(0, 0)),
            mock.patch.object(
                dbtool, "MissingRequiredTables", return_value=["exp_level_growth"]
            ),
        ):
            with self.assertRaisesRegex(database.DbToolError, "exp_level_growth"):
                dbtool.ReconcileDatabase(settings)

    def test_command_reset_never_calls_migration_runner(self) -> None:
        settings = self.DummySettings()
        spy_calls: list[tuple] = []

        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "Connect", return_value=self.FakeConnection()),
            mock.patch.object(dbtool, "DatabaseExists", return_value=False),
            mock.patch.object(dbtool, "CreateDatabase", return_value=None),
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(dbtool, "ApplySqlFiles", return_value=None),
            mock.patch.object(dbtool, "MissingRequiredTables", return_value=[]),
            mock.patch.object(
                dbtool,
                "RunAllMigrations",
                side_effect=lambda *a, **k: spy_calls.append((a, k)),
            ),
        ):
            result = dbtool.CommandReset(argparse.Namespace(yes=True, no_backup=True))

        self.assertEqual(result, 0)
        self.assertEqual(spy_calls, [])

    def test_command_reset_backs_up_before_drop_by_default(self) -> None:
        settings = self.DummySettings()
        events: list[str] = []

        class _Cursor:
            def execute(self, statement, *args, **kwargs) -> None:
                events.append(
                    "drop" if statement.startswith("DROP DATABASE") else statement
                )

        class _Connection:
            def cursor(self):
                return _Cursor()

            def close(self) -> None:
                return None

        backup_path = dbtool.REPO_ROOT / "db-backups" / "testdb_reset.sql"
        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "ConfirmOrRaise"),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(
                dbtool,
                "RunBackup",
                side_effect=lambda _settings: events.append("backup") or backup_path,
            ),
            mock.patch.object(dbtool, "Connect", return_value=_Connection()),
            mock.patch.object(
                dbtool,
                "CreateDatabase",
                side_effect=lambda _settings: events.append("create"),
            ),
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(
                dbtool,
                "ApplySqlFiles",
                side_effect=lambda *_args: events.append("apply"),
            ),
            mock.patch.object(dbtool, "MissingRequiredTables", return_value=[]),
        ):
            result = dbtool.CommandReset(argparse.Namespace(yes=True, no_backup=False))

        self.assertEqual(result, 0)
        self.assertEqual(events, ["backup", "drop", "create", "apply"])

    def test_command_reset_no_backup_skips_backup_and_preserves_drop(self) -> None:
        settings = self.DummySettings()
        events: list[str] = []

        class _Cursor:
            def execute(self, statement, *args, **kwargs) -> None:
                events.append("drop")

        class _Connection:
            def cursor(self):
                return _Cursor()

            def close(self) -> None:
                return None

        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "Connect", return_value=_Connection()),
            mock.patch.object(dbtool, "RunBackup") as backup,
            mock.patch.object(
                dbtool,
                "CreateDatabase",
                side_effect=lambda _settings: events.append("create"),
            ),
            mock.patch.object(dbtool, "AllSqlFiles", return_value=[]),
            mock.patch.object(
                dbtool,
                "ApplySqlFiles",
                side_effect=lambda *_args: events.append("apply"),
            ),
            mock.patch.object(dbtool, "MissingRequiredTables", return_value=[]),
        ):
            result = dbtool.CommandReset(argparse.Namespace(yes=True, no_backup=True))

        self.assertEqual(result, 0)
        backup.assert_not_called()
        self.assertEqual(events, ["drop", "create", "apply"])

    def test_command_reset_backup_failure_happens_before_drop(self) -> None:
        settings = self.DummySettings()
        with (
            mock.patch.object(dbtool, "LoadDatabaseSettings", return_value=settings),
            mock.patch.object(dbtool, "ConfirmOrRaise"),
            mock.patch.object(dbtool, "DatabaseExists", return_value=True),
            mock.patch.object(
                dbtool,
                "RunBackup",
                side_effect=database.DbToolError(
                    "dump has no completion trailer: db-backups/testdb.sql "
                    "(incomplete dump left at db-backups/testdb.sql)"
                ),
            ),
            mock.patch.object(dbtool, "Connect") as connect,
        ):
            with self.assertRaisesRegex(database.DbToolError, "incomplete dump"):
                dbtool.CommandReset(argparse.Namespace(yes=True, no_backup=False))

        connect.assert_not_called()

    def test_main_no_args_returns_usage_error(self) -> None:
        stderr = io.StringIO()
        with (
            mock.patch.object(dbtool.sys.stdin, "isatty", return_value=True),
            contextlib.redirect_stderr(stderr),
            self.assertRaises(SystemExit) as context,
        ):
            dbtool.Main([])

        self.assertEqual(context.exception.code, 2)
        self.assertIn("usage:", stderr.getvalue())


def _achievement_seed_offsets() -> dict[int, int]:
    text = (REPO_ROOT / "sql/achievement.sql").read_text(encoding="utf-8")
    create = next(
        statement
        for statement in dbtool.SplitSqlStatements(text)
        if "CREATE TABLE" in statement
    )
    columns = re.findall(r"^\s*`([^`]+)`", create, re.MULTILINE)
    id_index = columns.index("achievement_id")
    offset_index = columns.index("packet_offset_id")
    result = {}
    for raw in re.findall(
        r"^INSERT INTO achievement VALUES \((.*)\);$", text, re.MULTILINE
    ):
        fields = next(
            csv.reader([raw], quotechar="'", doublequote=True, skipinitialspace=True)
        )
        if len(fields) != len(columns):
            raise AssertionError("achievement row does not match CREATE TABLE")
        aid = int(fields[id_index])
        if aid in result:
            raise AssertionError(f"duplicate achievement {aid}")
        result[aid] = int(fields[offset_index])
    return result


def _achievement_offset_digest(offsets: dict[int, int]) -> str:
    raw = "".join(f"{aid}|{offsets[aid]}\n" for aid in sorted(offsets))
    return hashlib.sha256(raw.encode("ascii")).hexdigest()


class AchievementSeedOffsetTests(unittest.TestCase):
    def test_achievement_seed_literal_ordinals(self) -> None:
        offsets = _achievement_seed_offsets()
        for aid, ordinal in ((197, 18), (198, 19), (390, 146), (391, 147), (392, 148)):
            with self.subTest(achievement=aid):
                self.assertEqual(offsets[aid], ordinal)

    def test_achievement_seed_unique_projection_and_unproven_rows(self) -> None:
        offsets = _achievement_seed_offsets()
        self.assertEqual(len(offsets), 746)
        self.assertEqual(
            {aid for aid, offset in offsets.items() if offset == 65535},
            {1107, 1108, 1109, 1110, 1221},
        )
        proven = [offset for offset in offsets.values() if offset != 65535]
        self.assertEqual(len(proven), 741)
        self.assertTrue(all(0 <= offset < 1024 for offset in proven))
        self.assertEqual(len(set(proven)), 741)
        self.assertEqual([aid for aid, offset in offsets.items() if offset == 0], [100])

    def test_achievement_seed_full_map_digest(self) -> None:
        # ASCII achievement ID|stored offset + LF, in ascending achievement ID order.
        expected = "607f9410b0e5b57db06d14c8353544bd5b1e098afa61352e5033e77aa81fe1f5"
        self.assertEqual(
            _achievement_offset_digest(_achievement_seed_offsets()), expected
        )


class RetainerOffsetWidthMigrationTests(unittest.TestCase):
    def test_retainer_offset_migration_widens_the_column_once(self) -> None:
        path = REPO_ROOT / "tools" / "migrations" / "005_retainer_cd_id_offset_width.py"
        module = dbtool.LoadMigrationModule(path)

        class _Cursor:
            def __init__(self) -> None:
                self.data_type = "tinyint"
                self.altered: list[str] = []
                self.row = None

            def execute(self, query: str, params=()) -> None:
                if query.startswith("ALTER TABLE"):
                    self.altered.append(query)
                    self.data_type = "smallint"
                elif "information_schema.columns" in query:
                    self.row = (1,) if self.data_type == "tinyint" else None
                else:
                    self.row = (1,)

            def fetchone(self):
                return self.row

        cursor = _Cursor()
        self.assertTrue(module.check_preconditions(cursor))
        self.assertTrue(module.needs_to_run(cursor))
        module.migrate(cursor, None)
        self.assertEqual(len(cursor.altered), 1)
        self.assertIn("smallint(5) unsigned NOT NULL DEFAULT 0", cursor.altered[0])
        self.assertFalse(module.needs_to_run(cursor))

        sql = (REPO_ROOT / "sql" / "retainers.sql").read_text(encoding="utf-8")
        self.assertIn("`cd_id_offset` smallint(5) unsigned NOT NULL DEFAULT 0", sql)


class SqlSchemaNamingTests(unittest.TestCase):
    RETIRED_TABLES = (
        "accessory",
        "actorclass",
        "actorclass_graphic",
        "chara_creation_linkshell_policies",
        "chara_customattributes",
        "chara_friendlist",
        "chara_npclinkshell",
        "chara_statuseffect",
        "consumable_effects",
        "exp_base",
        "fishing_areas",
        "fishing_bait",
        "fishing_bait_rules",
        "fishing_pool_entries",
        "fishing_pool_items",
        "fishing_pools",
        "gathering_item_pool_entries",
        "gathering_item_pools",
        "gathering_pool_items",
        "gathering_points",
        "gathering_pools",
        "gc_seal_shop_items",
        "mob_pool_modifiers",
        "mob_spawn_modifiers",
        "monster_pool_modifiers",
        "monster_races",
        "monster_skill_lists",
        "monster_spawn_modifiers",
        "monster_spell_lists",
        "passivegl_craft",
        "server_fishing_areas",
        "server_fishing_bait_rules",
        "server_fishing_pool_entries",
        "server_fishing_pools",
        "server_gathering_item_pool_entries",
        "server_gathering_item_pools",
        "server_gathering_points",
        "shop_items",
    )
    RENAMED_TABLES = (
        "chara_custom_attributes",
        "chara_friend_list",
        "chara_npc_linkshells",
        "chara_status_effects",
        "actor_class",
        "actor_class_graphic",
        "passive_guildleve_craft",
        "exp_level_growth",
        "mob_races",
        "mob_skill_lists",
        "mob_spell_lists",
    )
    # (table, old column, new column)
    RENAMED_COLUMNS = (
        ("accounts", "priv", "privilege"),
        ("chara", "gmlevel", "gm_level"),
        ("chara", "do_rename", "rename_required"),
        ("chara_achievements", "time_done", "completed_at"),
        ("chara_appearance", "mainhand", "main_hand"),
        ("chara_appearance", "offhand", "off_hand"),
        ("chara_retainers", "do_rename", "rename_required"),
        ("chara_timers", "thousandmaws", "thousand_maws"),
        ("chara_timers", "dzemaeldarkhold", "dzemael_darkhold"),
        ("chara_timers", "bowlofembers_hard", "bowl_of_embers_hard"),
        ("chara_timers", "bowlofembers", "bowl_of_embers"),
        ("chara_timers", "aurumvale", "aurum_vale"),
        ("chara_timers", "cutterscry", "cutters_cry"),
        ("chara_timers", "battle_goldenbazaar", "battle_golden_bazaar"),
        ("chara_timers", "howlingeye_hard", "howling_eye_hard"),
        ("chara_timers", "howlingeye", "howling_eye"),
        ("chara_timers", "castrumnovum", "castrum_novum"),
        ("chara_timers", "bowlofembers_extreme", "bowl_of_embers_extreme"),
        ("chara_timers", "companybehests", "company_behests"),
        ("chara_timers", "returntimer", "return_timer"),
        ("mob_races", "monster_race_id", "mob_race_id"),
        ("reserved_names", "user_id", "account_id"),
        ("servers", "numchars", "character_count"),
        ("servers", "maxchars", "max_characters"),
        ("supportdesk_tickets", "lang_code", "language_code"),
    )

    @staticmethod
    def _tables() -> dict[str, set[str]]:
        """Map each table created by sql/*.sql to its column names."""
        tables: dict[str, set[str]] = {}
        for path in sorted((REPO_ROOT / "sql").glob("*.sql")):
            text = path.read_text(encoding="utf-8")
            for match in re.finditer(
                r"CREATE TABLE(?: IF NOT EXISTS)?\s+`(\w+)`\s*\((.*?)^\)",
                text,
                re.S | re.M,
            ):
                tables[match.group(1)] = set(
                    re.findall(r"^\s+`(\w+)`\s", match.group(2), re.M)
                )
        return tables

    def test_sql_tree_creates_no_retired_table(self) -> None:
        tables = self._tables()
        self.assertGreater(len(tables), 50)
        for table in self.RETIRED_TABLES:
            with self.subTest(table=table):
                self.assertNotIn(table, tables)

    def test_sql_tree_creates_the_renamed_tables(self) -> None:
        tables = self._tables()
        for table in self.RENAMED_TABLES:
            with self.subTest(table=table):
                self.assertIn(table, tables)

    def test_sql_tree_uses_the_current_column_names(self) -> None:
        tables = self._tables()
        for table, old, new in self.RENAMED_COLUMNS:
            with self.subTest(table=table, column=new):
                self.assertIn(new, tables[table])
                self.assertNotIn(old, tables[table])


if __name__ == "__main__":
    unittest.main()
