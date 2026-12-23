"""Center Blizzara on the caster, limit Protect to the party, and match status class-change loss to the client."""

ACTIONS_TABLE = "actions"
STATUS_TABLE = "status_effects"

# (table, id, columns, earlier seeded values, new values). A row holding other
# values is left alone.
BLIZZARA = (
    ACTIONS_TABLE,
    27309,
    ("main_target", "range", "aoe_target"),
    (768, 20, 0),
    (31, 8, 1),
)
PROTECT = (ACTIONS_TABLE, 27351, ("valid_target",), (49205,), (49213,))
STATUS_FLAGS = (
    (223063, 16409, 16665),
    (223068, 9, 265),
    (223078, 9, 265),
    (223219, 8209, 8465),
    (223220, 3081, 3337),
    (223244, 257, 1),
    (223245, 9, 265),
    (223248, 36889, 37145),
    (223250, 16401, 16657),
    (223251, 1048601, 1048857),
    (223252, 8209, 8465),
    (223253, 9, 265),
)
CHANGES = (BLIZZARA, PROTECT) + tuple(
    (STATUS_TABLE, status_id, ("flags",), (seeded,), (flags,))
    for status_id, seeded, flags in STATUS_FLAGS
)


def migration_name() -> str:
    return "match client command areas and status loss"


def check_preconditions(cur) -> bool:
    for table in (ACTIONS_TABLE, STATUS_TABLE):
        cur.execute(
            "SELECT 1 FROM information_schema.tables "
            "WHERE table_schema = DATABASE() AND table_name = ?",
            (table,),
        )
        if cur.fetchone() is None:
            return False
    return True


def _where(columns) -> str:
    return " AND ".join(["`id` = ?"] + [f"`{column}` = ?" for column in columns])


def needs_to_run(cur) -> bool:
    for table, row_id, columns, seeded, _ in CHANGES:
        cur.execute(
            f"SELECT 1 FROM `{table}` WHERE {_where(columns)}", (row_id, *seeded)
        )
        if cur.fetchone() is not None:
            return True
    return False


def migrate(cur, db) -> None:
    for table, row_id, columns, seeded, values in CHANGES:
        assignments = ", ".join(f"`{column}` = ?" for column in columns)
        cur.execute(
            f"UPDATE `{table}` SET {assignments} WHERE {_where(columns)}",
            (*values, row_id, *seeded),
        )
