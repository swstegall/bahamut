# Support desk

The client's support desk asks the map service for FAQ text, a list of ticket
issues, and the player's own help ticket. Map answers each request on the
player's session.

[`map_packet_processor.cpp`](../../src/map/map_packet_processor.cpp) routes the
requests to their handlers in
[`session_lifecycle.cpp`](../../src/map/session_lifecycle.cpp). The packets live
under [`src/common/protocol/game/`](../../src/common/protocol/game/) and are
listed in the [opcode reference](../protocol/opcodes.md).

## Requests and replies

| Request | Reply | Result |
|---|---|---|
| `FaqListRequest` `0x01D0` | `FaqListResponse` `0x01D0` | Two fixed FAQ titles |
| `FaqBodyRequest` `0x01D1` | `FaqBodyResponse` `0x01D1` | One fixed FAQ body |
| `GMTicketIssuesRequest` `0x01D2` | `IssueListResponse` `0x01D2` | Five fixed issue names |
| `StartGMTicketRequest` `0x01D3` | `StartGMTicket` `0x01D3` | Flag 1 when the player has an open ticket, else 0 |
| `GMTicketRequest` `0x01D4` | `GMTicket` `0x01D4` | Title and body of the newest open ticket |
| `GMSupportTicket` `0x01D5` | `GMTicketSentResponse` `0x01D5` | Saves a ticket, then flag 1, or flag 0 when it is not saved |
| `EndGMTicketRequest` `0x01D6` | `EndGMTicket` `0x01D6` | Closes the player's open tickets, then 1, or 0 when they are not closed |

## FAQ and issue lists

The three list replies send placeholder text compiled into
`session_lifecycle.cpp`: `defaultFaqListTitles`, `defaultFaqBodyText` and
`defaultIssueListStrings`. The language code in each request and the FAQ index
in a body request are recorded on the session and select nothing, so every
player gets the same text for every FAQ.

The `supportdesk_faqs` and `supportdesk_issues` tables are seeded from
[`sql/supportdesk_faqs.sql`](../../sql/supportdesk_faqs.sql) and
[`sql/supportdesk_issues.sql`](../../sql/supportdesk_issues.sql). No service
reads them.

## Tickets

Tickets live in the `supportdesk_tickets` table, which
[`sql/supportdesk_tickets.sql`](../../sql/supportdesk_tickets.sql) defines
without seed rows. A ticket belongs to a character name, not a character id.
A rename leaves the ticket with the old name, and a character that later takes
that name sees it. No GM command reads the table.

Filing a ticket inserts its name, title, body and language code. New rows are
open. The issue index in the request is recorded on the session and not saved.
A player can hold several open tickets, because filing does not check for an
existing one. The map engine turns ticket saving on at startup. Without it, as
in packet tests, the reply is the same and no row is written.

The request carries up to 128 bytes of title and 2048 bytes of body. Only the
first 8 bytes of the request are required, and a shorter title or body reads as
what arrived. `GMTicket` is `0x880` bytes, a `0x80` byte title and a `0x800`
byte body. The client copies both whole, so each is NUL terminated, cut on a
UTF-8 boundary and zero filled. A saved body over 2047 bytes is shown cut.

These choices are calibration, not retail evidence. A player with several open
tickets is shown the newest. A player with no open ticket receives empty text.
`EndGMTicketRequest` carries no ticket id, so it closes all of the player's open
tickets.

## Failures

A request that does not parse, a session that does not exist, and a reply that
cannot be built each end the request with no reply.

A filing that cannot be saved, including one from a session with no loaded
character while saving is on, answers `GMTicketSentResponse` with flag 0. A
close that fails or has no loaded character answers `EndGMTicket` with 0. A
failed read of `supportdesk_tickets`, or a ticket status or text request with no
loaded character, sends no reply. A failed read or write reports
`support-desk-save-failed`. A failed save does not record the ticket on the
session.
