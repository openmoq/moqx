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
stream. Until the OK, the range is still `{0,0}`, and an early
`{L.group, L.object+1}` is delivered.

Only Next Group Start is exposed. Everything upstream sends before the OK is
after L. Next Object (start L+1) and Largest Group (start `{L.group,0}`) admit
all of it correctly, and an absolute start does not depend on Largest.

## Where this starts

This plan sits on top of the resume-Largest stack:

| PR | State | What it provides |
|---|---|---|
| openmoq/moxygen#550 | merged (`23223772`) | `LargestPromise`, `largestReady()`, `updateLargest` → `resolveStart`, fills and relative filters wait for Largest |
| openmoq/moqx#876 | in review | relay completes the promise from upstream's REQUEST_UPDATE_OK; LF setup waits on `largestReady()` before capturing initial state |
| openmoq/moqx#877 | in review | `attachSubscriber` is a coroutine: it adds the subscriber, waits on `largestReady()`, then checks the range and calls `updateLargest`. SUBSCRIBE_OK waits for that |

#876 pins moxygen to `d80b5ca` (#550's head before merge). That pin commit is
dropped when a moxygen sync on main reaches `23223772` or later. Start this work
from `resume-largest-subscribe` (#877) and rebase as the stack lands.

## Plan

### 1. Forward Next Group Start upstream

When the first subscriber asks for `relativeStart(0)`, `makeUpstreamSubReq`
keeps that filter. Otherwise it sends Next Object as today. The publisher
resolves the start against its own Largest, so it does not send the tail of
group L.group at all. This closes the race regardless of datagrams, object IDs
or subgroup layout.

The upstream's effective start is `{L.group+1, 0}`, from the Largest L in
upstream's SUBSCRIBE_OK. If the OK does not carry a Largest, `relativeStart(0)`
behaves like Next Object and does not constrain later subscribers.

Record the upstream's effective start where step 3 can read it, on the relay's
upstream entry for the track.

### 2. The first subscriber's range (done in #550)

When the OK arrives, `updateLargest` → `resolveStart` moves the first
subscriber's start from `{0,0}` to `{L.group+1, 0}`. Step 3 depends on this:
without it, the group L.group objects that flow after a widen reach the first
subscriber.

### 3. Widen when a later subscriber needs the current group

A subscriber that arrives while the OK is in flight already waits for it. In
`attachSubscriber` (relay-exec path) and the LF paths
(`subscribeFromSubscriberExec`: the Ready path calls `attachSubscriber`; the
isNew path waits on `publisherFwd->largestReady()` before
`InitialTrackState::capture`), widen when both hold:

- the subscriber's resolved start is below the upstream's effective start
  (Next Object, Largest Group, or an absolute start inside group L.group), and
- `forwarder->largest() < {L.group+1, 0}`: an object of group L.group+1 has not
  arrived since the OK.

Once group L.group+1 has begun, group L.group is finished upstream, and its
past objects come from a fill or FETCH as today. A widen would not recover them.

To widen, register a pending Largest on the forwarder and send REQUEST_UPDATE
upstream with `filter=nextObject()`, on the publisher's executor like
`doSubscribeUpdate` (which already takes a `LargestPromise` and an
`onLargest` callback). Complete the promise with the LARGEST_OBJECT from
REQUEST_UPDATE_OK. The waits from #876 and #877 then hold the new subscriber's
SUBSCRIBE_OK until the promise completes, and `updateLargest` re-resolves its
start.

- Widen once per upstream subscription. Subscribers that arrive while the widen
  is in flight wait on the same promise. After the widen, the upstream's
  effective start does not constrain later subscribers.
- Objects can race the widen's OK. The new subscriber's start is resolved
  against the stale L, so it is `{L.group, L.object+1}`. The publisher resolves
  Next Object at its own Largest L', so everything it sends is after L', inside
  both the stale range and the final one. When the OK reports L',
  `resolveStart` moves the start to L'+1.
- `largestReady()` waits for every promise pending when it is called, so a
  pending widen also holds resumes and fills on the same forwarder until it
  completes. That is correct (they all need the newer Largest), but it means an
  unanswered widen holds them too. See Risks.

### 4. moxygen changes

- A public way to register a pending Largest on `MoQForwarder`. Today only
  `fireForwardChanged` (private) creates one.
- `MoQForwarder::Subscriber::requestUpdate` adds LARGEST_OBJECT to its OK only
  when the update carries `forward`. The spec requires it whenever the track has
  objects, which matters when the upstream is a moqx peer whose forwarder
  answers the widen.

## Spec

- Editor's copy §7.4: a relay MUST compute Largest Object only from an upstream
  subscription whose filters match or are wider than the downstream request.
  Otherwise it MUST establish, widen or unpause one and use the resulting
  LARGEST_OBJECT. An upstream Next Group Start with a downstream Next Object is
  that case.
- §9.5.1 (d16 §9.11.1, d18): an update can decrease the Start Location. In all
  three versions the filter is a parameter, so a relative Next Object filter can
  be sent.
- §9.19.17: a publisher MUST include LARGEST_OBJECT in REQUEST_UPDATE_OK once
  the track has objects.

## Risks

- A refused widen ends the shared upstream subscription with UPDATE_FAILED
  (§9.5.1), which takes the first subscriber with it. A fallback is to
  re-subscribe upstream with Next Object.
- An unanswered widen holds every waiter on the forwarder. MoQSession does not
  apply `requestTimeout` to REQUEST_UPDATE yet
  (facebookexperimental/moxygen#306). Once it does, a timeout fails the update,
  the relay drops the promise, and the empty completion releases the waiters.
  Until then this is the same exposure that a resume already has.
- Third-party publishers have not been checked for honoring a filter update or
  for including LARGEST_OBJECT. Without it, the promise completes empty and the
  new subscriber reports the stale Largest.
- The cache records L from the OK but does not receive the rest of group
  L.group. A FETCH for that range should become a miss interval and go upstream
  (`MoqxCache.cpp`, the "Live track or known past data" branch). The path for an
  object in progress has not been traced.

## Tests

All three relay modes (SingleThread, RelayExec, LocalForwarder), following
`MoqxRelayResumeTest` in `test/MoqxRelayFetchTests.cpp`, which holds the
publisher's REQUEST_UPDATE_OK with `HeldResumeHandle`.

- First subscriber with Next Group Start: upstream gets `relativeStart(0)`, and
  an object that beats the OK is not delivered.
- A Next Object subscriber arrives before the group boundary: the relay widens,
  the new subscriber's SUBSCRIBE_OK reports L', and the first subscriber does
  not receive group L.group.
- A subscriber arrives after the boundary: no widen.
- Two subscribers arrive during one widen: one REQUEST_UPDATE upstream.
- The widen is refused.

## Rejected: gate Next Group Start subscribers until the OK

Before the OK, admit a group only once its object 0 is seen. An object `{g,0}`
that arrives before the OK proves g > L.group, because upstream sends only
objects after L. The gate has to key on a per-subscriber "start unresolved"
flag, not on Largest being empty: the forwarder's Largest advances with every
arriving object, and an empty Largest after the OK means an empty track.

It loses data when datagram 0 is lost, when a track has no object 0, or when a
subgroup that does not start at object 0 arrives first. Each case drops a
subgroup or a whole group. Fixing that needs a buffer for early objects in the
forwarder, while forwarding Next Group Start upstream avoids the decision
entirely.
