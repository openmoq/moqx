# Next Group Start through the relay (#1096)

## Problem

A downstream SUBSCRIBE with Next Group Start (`relativeStart(0)`) receives the
rest of the group in progress.

On the first subscriber, `subscribeImpl` adds the subscriber before upstream's
SUBSCRIBE_OK arrives, so the forwarder resolves its start without a Largest
Object, to `{0,0}`. Upstream is subscribed with Next Object
(`makeUpstreamSubReq` in `src/MoqxRelay.cpp` forces `nextObject()`), so it sends
from `{L.group, L.object+1}` onward, and the `{0,0}` range admits those objects.

openmoq/moxygen#550 (merged) makes `Subscriber::updateLargest` call
`resolveStart`, so the range is corrected when the OK arrives. A race remains:
objects travel on data streams and can arrive before the OK on the request
stream, and an early `{L.group, L.object+1}` is delivered.

## Where this starts

| PR | State | What it provides |
|---|---|---|
| openmoq/moxygen#550 | merged (`23223772`) | `LargestPromise`, `largestReady()`, `updateLargest` → `resolveStart` |
| openmoq/moqx#876 | in review | the relay completes the promise from upstream's REQUEST_UPDATE_OK; the LF setup waits on `largestReady()` |
| openmoq/moqx#877 | in review | `attachSubscriber` waits on `largestReady()` before SUBSCRIBE_OK |

#876 pins moxygen to `d80b5ca` until a moxygen sync on main reaches `23223772`.
Start the moqx work from `resume-largest-subscribe` (#877).

## Approach

Subscribe upstream with Next Group Start when the first subscriber asks for it,
then widen to Next Object as soon as the OK arrives:

```
upstreamFilter = NextObject
widen = false
if downstream filter == NextGroupStart:
  upstreamFilter = NextGroupStart
  widen = true

SUBSCRIBE upstream with upstreamFilter
if widen and SUBSCRIBE_OK carries a Largest:
  REQUEST_UPDATE upstream with filter = NextObject
```

Upstream does not send the tail of the current group before the OK, so nothing
can beat it. After the widen, the upstream subscription is plain Next Object, as
today, so later subscribers and filter updates need no new logic.

Example: the publisher is at `{7,3}` when it gets the SUBSCRIBE and at `{7,5}`
when it gets the REQUEST_UPDATE.

```
A ──SUB NGS──▶ R ──SUB NGS──▶ P            (P resolves start {8,0})
               R ◀──SUB_OK L={7,3}── P     A.start := {8,0} (#550)
               R ──REQ_UPDATE nextObject──▶ P   (P sends from {7,6})
               R ◀── {7,6} {7,7} ...
               R ◀──REQ_UPDATE_OK L={7,5}── P

R receives:  {7,6} {7,7} {7,8} {7,9} {8,0} ...
A receives:                          {8,0} ...
R never sees {7,4} {7,5}: published during the widen round trip.
```

A refused widen ends the upstream subscription. Every downstream subscriber gets
PUBLISH_DONE and can subscribe again. The relay does not retry.

## Steps

### 1. moxygen: LARGEST_OBJECT in every REQUEST_UPDATE_OK

`MoQForwarder::Subscriber::requestUpdate` adds LARGEST_OBJECT to its OK only
when the update carries `forward` and the subscriber is forwarding. The spec
requires it in every REQUEST_UPDATE_OK once the track has objects. Report the
forwarder's Largest after the wait.

Without this, a widen against a moqx upstream completes its promise empty, and
a subscriber waiting on it resolves against a stale Largest (Problem 1 below).
It stands alone and can land first.

### 2. moxygen: register a pending Largest from outside the forwarder

Today only `fireForwardChanged` (private) creates a pending Largest. Add a
public call that registers one and returns the `LargestPromise`, so the relay
can hold subscribers for the widen's OK.

### 3. moqx: the cache treats the widen gap as a miss

The cache never receives the objects published during the widen round trip
(`{7,4}`–`{7,5}` above). A FETCH that covers them must go upstream, not return
FETCH_OK with them missing. The upstream Largest from the REQUEST_UPDATE_OK
reaches the cache through `cacheUpstreamLargest`, and it does not mean the
cache holds everything up to it. Trace the "Live track or known past data"
branch in `MoqxCache.cpp` and fix it if needed, with a test. This can land
before step 4.

### 4. moqx: Next Group Start upstream, then widen

- `makeUpstreamSubReq` keeps `relativeStart(0)` when the first subscriber asks
  for it, and the caller records that a widen is due. Both the relay-exec path
  (`subscribeImpl`) and the LF first-subscriber path build the upstream request
  with it.
- When the upstream SUBSCRIBE_OK arrives with a Largest, register the pending
  Largest (step 2) before any waiting subscriber is released, then send
  REQUEST_UPDATE with `filter = nextObject()` on the publisher's executor, as
  `doSubscribeUpdate` does. Complete the promise from the OK's LARGEST_OBJECT,
  and pass it to the cache with `cacheUpstreamLargestCallback`.
- Subscribers that arrive during the first SUBSCRIBE or during the widen
  already wait on `largestReady()` (#876, #877), so their SUBSCRIBE_OK carries
  the widened Largest.
- If the update fails, end the upstream subscription as for any upstream error.

## Problems this addresses

### Problem 1: a subscriber joins during the widen and does not wait

```
R ◀──SUB_OK L={7,3}
R ──REQ_UPDATE──▶ P
     B ──SUB NextObject──▶ R     R.largest = {7,3}
     R ──SUB_OK L={7,3}──▶ B     B.start = {7,4}
R ◀── {7,6} {7,7} ...
B receives {7,6} {7,7} ...       {7,4} {7,5} missing, no error
```

Registering the pending Largest when the OK is processed (steps 2 and 4) makes
B wait. It then resolves against the larger of L' and the objects seen, and its
OK reports that Largest. Step 1 makes sure L' is there when the upstream is
moqx.

### Problem 2: the cache gap

```
C ──FETCH {7,0}..{7,9}──▶ R cache
cache has:   ·  ·  ·  ·  ·  ·  6  7  8  9
{7,0}–{7,3}: before the subscription start → miss → upstream FETCH
{7,4}–{7,5}: after the start, never received → must also be a miss (step 3)
```

### Problem 3: the widen is refused

```
R ──REQ_UPDATE nextObject──▶ P
R ◀──REQUEST_ERROR / UPDATE_FAILED── P
R ──PUBLISH_DONE──▶ A, B ...     subscribers resubscribe
```

Accepted. A publisher that cannot update a filter cannot serve Next Group
Start through a shared upstream subscription.

### Not problems

| Case | Why it's fine |
|---|---|
| The group boundary passes before the widen | Next Object starts after the publisher's Largest in the new group. Objects already sent under Next Group Start arrived. The gap is the rest of the old group (Problem 2). |
| Widen objects arrive before its OK | They are after L', outside A's range, and inside the range of any waiting subscriber. |
| SUBSCRIBE_OK without a Largest | Next Group Start already behaves like Next Object. Skip the widen. |
| An existing subscriber moves its start earlier | After the widen, upstream is Next Object, as today. |
| Relay chain | The upstream relay handles Next Group Start the same way. Step 1 gives its REQUEST_UPDATE_OK a Largest. |

## Risks

- An unanswered widen holds every waiter on the forwarder until the session
  times out the REQUEST_UPDATE, which MoQSession does not do yet
  (facebookexperimental/moxygen#306). A resume has the same exposure.
- Third-party publishers have not been checked for honoring a filter update or
  for including LARGEST_OBJECT. Without LARGEST_OBJECT, waiting subscribers
  resolve against the objects seen, which can be stale (Problem 1).

## Tests

All three relay modes (SingleThread, RelayExec, LocalForwarder), following
`MoqxRelayResumeTest` in `test/MoqxRelayFetchTests.cpp`, which holds the
publisher's REQUEST_UPDATE_OK with `HeldResumeHandle`.

- moxygen: REQUEST_UPDATE_OK carries LARGEST_OBJECT for a filter-only update.
- First subscriber with Next Group Start: upstream gets `relativeStart(0)`, then
  a REQUEST_UPDATE with `nextObject()`; an object of the current group that
  arrives before the OK is not delivered.
- A Next Object subscriber arrives during the widen: its SUBSCRIBE_OK waits and
  reports L', and it receives every object after L'.
- A FETCH over the widen gap goes upstream.
- The widen is refused: every downstream subscriber gets PUBLISH_DONE.
- SUBSCRIBE_OK without a Largest: no widen.

## Rejected

- Gating Next Group Start subscribers until they see object 0: it loses data
  when datagram 0 is lost, when a track has no object 0, or when a subgroup
  that does not start at object 0 arrives first.
- Widening only when a later subscriber needs the current group: a widen cannot
  be sent before SUBSCRIBE_OK (moxygen's `subscribe()` returns the handle with
  the OK), so it needs queueing, a per-track decision, and a forwarder callback
  for filter updates. Always widening needs none of these.
