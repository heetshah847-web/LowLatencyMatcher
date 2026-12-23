# FIX 4.4 order entry

`ome_fix_gateway` accepts FIX 4.4 sessions and forwards orders to `ome_server` over the binary protocol. It supports a small message set, listed below. Anything outside it gets a session-level Reject.

```text
FIX clients ──TCP──> ome_fix_gateway ──one binary session──> ome_server
                     │  session layer (per CompID)
                     │  order router (ClOrdID ↔ engine OrderID)
                     └─ fix_state/sessions/<CompID>.log, fix_state/router.log
```

```sh
build/ome_server 9000 1 orders.bin
build/ome_fix_gateway 9878 9000 fix_state OME   # [fix_port] [engine_port] [state_dir] [comp_id]
```

The gateway prints `FIX_PORT <port>` when it is listening. Port 0 picks an ephemeral port.

## Framing

- `8=FIX.4.4`, `9=BodyLength`, `35=MsgType` must be the first three fields. `10=CheckSum` (sum of all preceding bytes mod 256, three digits) is last.
- BodyLength is 1–4 digits with no leading zero, and at most 4,096.
- Tags are positive decimal integers. Values are non-empty and contain no SOH. Data fields (length-prefixed binary, such as tag 95/96) are not supported.
- Garbled input is skipped without consuming a sequence number, as FIX requires. The reader resynchronises at the next `8=FIX.4.4<SOH>9=`. Garbled input includes a bad checksum, a bad length, a malformed field, or `MsgType` that isn't third.
- Outbound header order is fixed: 35, 49, 56, 34, 43, 52, 122, then the body in insertion order.

## Session messages

| MsgType | Name | Behaviour |
|---|---|---|
| A | Logon | First message on a connection. Its SenderCompID (letters, digits, `_`, `-`, at most 32) selects the session; a second connection for a session already connected is closed. Needs `98=0` and `108` HeartBtInt of 1–300 s. `141=Y` resets both sequence numbers and requires `34=1`. |
| 0 | Heartbeat | Sent after HeartBtInt seconds without sending. A `112` TestReqID answers our TestRequest. |
| 1 | TestRequest | Answered with a Heartbeat carrying its `112`. We send one after 1.2 × HeartBtInt of silence and log out after 2.2 ×. |
| 2 | ResendRequest | `7` BeginSeqNo to `16` EndSeqNo (0 = everything). Stored application messages are resent with `43=Y` and `122` OrigSendingTime. Admin messages and missing numbers become one `35=4 123=Y` gap fill per run. Honoured even when it arrives beyond a gap. |
| 3 | Reject | Sent with `45` RefSeqNum, `371` RefTagID, `372` RefMsgType, `373` reason and `58` text. Received rejects are ignored. |
| 4 | SequenceReset | Gap fill (`123=Y`): moves the expected number to `36` NewSeqNo, which must exceed the message's own number. Reset mode: jumps to NewSeqNo whatever its own number, but never backwards. |
| 5 | Logout | Answered with a Logout, then the connection closes. |

### Sequence numbers

| Incoming MsgSeqNum | Result |
|---|---|
| Expected | Processed. |
| Higher | One ResendRequest from the expected number to infinity. The message is dropped and comes back in the resend. Further gapped messages don't repeat the request. |
| Lower, with `43=Y` | Ignored: already processed. `43=Y` without `122` is rejected. |
| Lower, without `43=Y` | Logout "MsgSeqNum too low", disconnect. |
| Missing | Logout, disconnect. |

A Logon above the expected number is accepted. We reply with our Logon and then a ResendRequest; the counterparty resends and gap-fills its Logon.

Sequence numbers and sent application messages persist per session. Reports for a counterparty that is offline are numbered and stored. When it logs on, our Logon shows the gap and it asks for them.

## Application messages

Prices are integer ticks (1–65,535) and quantities are positive 32-bit integers, as in the engine. Symbols are the engine's numeric symbols, 1–16.

### NewOrderSingle (D) → `NewOrder`

| Tag | Field | Required | Mapping |
|---|---|---|---|
| 11 | ClOrdID | yes | Unique per session for the life of the gateway state. |
| 55 | Symbol | yes | 1–16 |
| 54 | Side | yes | 1 Buy, 2 Sell |
| 38 | OrderQty | yes | > 0 |
| 40 | OrdType | yes | 1 Market, 2 Limit |
| 44 | Price | limit | Integer ticks. Ignored for market orders. |
| 59 | TimeInForce | no | 0 Day or 1 GTC → GTC (the engine has no session end). 3 IOC, 4 FOK. Default 0. |
| 1 | Account | no | Engine account, default 0. Self-trade prevention compares accounts. |
| 111 | MaxFloor | no | Iceberg peak (`display`). |
| 5001 | SelfTradePrevention | no | User-defined: 0 none, 1 cancel newest, 2 cancel oldest. |

The gateway assigns engine order IDs from 2^40 upward, so they can't collide with binary-protocol clients that pick their own IDs.

### OrderCancelRequest (F) → `CancelOrder`

Needs 11 (new ClOrdID), 41 OrigClOrdID and 54 Side. OrigClOrdID may be any ClOrdID the order has had in this session.

### OrderCancelReplaceRequest (G) → `ModifyOrder`

Needs 11, 41, 54, 38, 40 (`2` only) and 44. **OrderQty is the new total including fills.** The engine receives `OrderQty − CumQty` as the new remaining quantity, so OrderQty must exceed CumQty. Otherwise the request gets an OrderCancelReject and doesn't reach the engine. Priority follows the engine's rules: a same-price reduction keeps time priority; anything else re-enters the book and may trade at once.

### ExecutionReport (8)

Every report carries 37 OrderID (engine ID), 11 ClOrdID, 17 ExecID, 150 ExecType, 39 OrdStatus, 55, 54, 38, 44, 151 LeavesQty, 14 CumQty, 6 AvgPx (exact decimal, up to six places) and 1 Account.

| Engine event | ExecType / OrdStatus | Extra |
|---|---|---|
| `Accepted` | 0 New / 0 | |
| `Fill` (each side the gateway owns) | F Trade / 1 or 2 | 32 LastQty, 31 LastPx. The maker's report goes to the maker's session. |
| `Cancelled` for a cancel request | 4 / 4 | 41 OrigClOrdID; 11 is the cancel's ClOrdID |
| `Cancelled`, unsolicited | 4 / 4 | 58: "not filled" (IOC/market residual), "self-trade prevention" |
| `Modified` | 5 Replaced / 0 or 1 | 41 OrigClOrdID |
| `Rejected` for a new order | 8 / 8 | 103 OrdRejReason, 58 |

OrdRejReason: 6 duplicate ClOrdID (refused before the engine), 11 invalid order (`Invalid`), 3 book full (`Capacity`), 99 other (for example FOK not fillable, trading phase).

### OrderCancelReject (9)

434 CxlRejResponseTo is 1 for a cancel and 2 for a replace. 102 CxlRejReason:

- 0: too late (the order existed but is no longer live, or the engine reports it unknown)
- 1: unknown order
- 2: replace OrderQty at or below CumQty
- 6: duplicate ClOrdID
- 99: other engine rejects

### Session-level Reject (3) for application messages

Raised for a missing required tag (373=1), a value out of range (5) such as Side 3, a malformed number (6) such as Price 10.5, or an unsupported MsgType (11). The ClOrdID of a rejected message is not used up.

## Duplicate protection

A command must not execute twice, however it is resent:

1. **Session resend** (`43=Y`, old MsgSeqNum): the session layer drops it, because the number was already processed.
2. **Application resend** (`97=Y` or simply resent with a new MsgSeqNum): the ClOrdID was already used in this session, so the router answers without reaching the engine. A NewOrderSingle gets a reject with OrdRejReason 6. A cancel or replace gets an OrderCancelReject with reason 6.
3. **Gateway restart**: the router records each ClOrdID, and the next engine ID, in `router.log` *before* submitting. A new process replays the log, so cases 1 and 2 still hold.

ClOrdIDs of rejected, filled and cancelled orders stay used. Clear the state directory to start a new trading day.

## Limitations

- The gateway only sees events for requests it submits. A binary-protocol client trading against a FIX order produces a fill the FIX owner never hears about. Route all flow for an account through one entry point, or add a drop-copy feed (see P31).
- Order state is recorded after the engine answers. A gateway crash between the engine's answer and the log write loses those reports. Duplicate protection is unaffected.
- Session stores and logs are flushed to the kernel but not fsynced. They survive a process crash, not a power loss.
- One gateway thread. Requests reach the engine through one synchronous connection (`Client::execute`).
- No encryption or authentication beyond the CompID. The listener binds to loopback only.
- Not supported: repeating groups, OrderStatusRequest (H), mass cancel, Day expiry, decimal prices.
