---
title: "MOSH: A Relay Mesh for Media over QUIC"
abbrev: "MOSH"
category: info

docname: draft-frindell-moq-mosh-latest
submissiontype: IETF
number:
date:
v: 3
area: wit
workgroup: moq

author:
 -
    fullname: Alan Frindell

normative:
  moqt: I-D.ietf-moq-transport

informative:
  moql: I-D.draft-lcurley-moq-lite-07
  moqcluster: I-D.draft-lcurley-moq-cluster-01
  moqmix: I-D.draft-nandakumar-moq-mix-00
  moqfabric:
    title: "Fabric protocol"
    target: https://github.com/Quicr/moq-fabric/blob/main/docs/relay-protocol.md
    author:
      - org: Quicr
    date: 2026

--- abstract

MOSH is an extension to Media over QUIC Transport (MOQT) that lets relays form a mesh.
Relays exchange path-vector routes to each other and announce what their attached publishers serve.
A request travels only toward the relay that serves it, along the best route to that relay.
MOSH carries its state in MOQT tracks, so relays distribute it with the same subscription, caching and fan-out machinery they use for media.

--- middle

# Conventions and Definitions

{::boilerplate bcp14-tagged}

This document uses the terms Track, Group, Object, Location, Full Track Name, Track Namespace, Relay and Scope as defined in {{moqt}}.
Encodings use the notation of {{moqt}}: `(vi64)` is a variable-length integer, and `(..)` is a structure defined elsewhere.

Node:
: A relay that has negotiated MOSH with at least one peer.

Node ID:
: A non-zero 64-bit integer that names a Node in the mesh.
  An operator MAY configure it. Otherwise a Node picks it at random when it starts.

Boot ID:
: A 64-bit integer that a Node picks each time it starts.
  It changes on every start, and it SHOULD increase from one start to the next, for example by using the start time in milliseconds.
  The pair of Node ID and Boot ID names one run of a Node.

MOSH session:
: An MOQT session on which both endpoints negotiated MOSH.

Link Generation:
: A number a Node assigns to each MOSH session it opens or accepts, starting at 1.
  Within one Boot ID, each new session gets a higher number than every earlier one.

Link Cost:
: The cost of sending across one MOSH session, declared by the sending Node.

Attached publisher:
: A publisher on a session of a Node that is not a MOSH session.

Serving a Scope:
: A Node serves a Scope when it assigns a session that is not a MOSH session to that Scope, or is configured for it.

Route:
: A path from one Node to another, its cost, and flags.

Hop:
: One entry in a Route's path.

Announcement:
: A Track Namespace or Full Track Name that a Node can serve on behalf of its attached publishers.

Source Node:
: The Node that made an Announcement.

Source Cost:
: The cost the Source Node attaches to an Announcement.

Scope ID:
: A 64-bit integer that names an MOQT Scope across the mesh.


# Introduction

A single relay serves the publishers and subscribers connected to it.
A deployment with many relays needs them to find each other's publishers, choose a path between them, and avoid loops.

MOSH builds that mesh from three pieces:

1. Each Node publishes a Routes track to each neighbor on their shared MOSH session.
   It carries the Node's best Route to every Node it can reach, in the style of a path-vector protocol.
2. Each Node publishes one Announcements track for the mesh.
   It lists the namespaces and tracks that the Node's own publishers serve, in one Subgroup per Scope.
   Every other Node subscribes to it through the mesh, for the Scopes it serves.
3. A Node that receives a request from a subscriber picks a Source Node from the Announcements it holds.
   It adds a MOSH_SOURCE parameter naming that Node and forwards the request along its Route.
   Each later Node forwards the request toward the named Source Node without choosing again.

Subscriber interest travels only toward publishers.
A Node does not flood subscriptions or send a request toward a Node that did not announce the content.

A Node announces only what its own publishers serve.
It does not announce a track it only relays or caches, so two copies of a track do not appear as two sources.


## Relationship to Other Work {#related}

Most of MOSH's routing comes from the relay routing of moq-lite {{moql}}:

- path-vector Routes that lead to relays rather than to namespaces, with paths of at most 32 Hops;
- a Hop that names a relay and a per-session number, moq-lite's Session Number, which MOSH calls the Link Generation;
- ignoring a Route through the receiving relay itself, and remembering closed sessions so that a late Route through one does not return;
- announcing a closed session to the mesh, and marking a relay draining on GOAWAY (moq-lite's DEAD and DRAIN, which MOSH carries in TOPOLOGY_CHANGE);
- a Draining Route flag, under which a Route ranks lower but stays usable;
- Route ranking that breaks ties by the fewest Hops, then the lowest neighbor identifier;
- selecting a new best Route immediately, without a hold timer;
- a Link Cost of at least 1 added at every Hop;
- holding a source's announcements for 800 milliseconds after its last Route is lost;
- treating an announcement as a statement of what a relay can serve, not of what exists;
- forwarding a request along the Route to the relay whose announcement was chosen;
- breaking ties with a 64-bit FNV-1a rendezvous hash;
- a random non-zero relay identifier chosen at start.

From the MoQ Cluster extension {{moqcluster}}, MOSH takes:

- negotiation by a SETUP option that carries a relay identifier and a link cost;
- accumulated path costs;
- longest-prefix resolution;
- terminal refusals.

Scope IDs come from moq-fabric {{moqfabric}}.

MOSH differs from moq-lite in three ways:

- It carries its state in MOQT tracks. Routes travel on a session-level track and Announcements on one track per Node. Groups with snapshots replace moq-lite's SYNCED and ANNOUNCE_FLOOR revisions.
- A Node announces only its own attached publishers, where a moq-lite routing node re-announces the claims it learned.
- A Boot ID per Node replaces moq-lite's per-publisher Identity and Epoch.

Unlike MoQ Cluster, MOSH does not carry a hop path on every namespace advertisement.
A link failure changes one Route per Node behind the link, however many namespaces those Nodes serve.

MoQ Interconnect Exchange (MIX) {{moqmix}} also connects relays with state carried in MOQT tracks.
Like MOSH, it keeps reachability to relays apart from what each relay publishes, joins its state tracks with a fill, and keeps a path to each relay from every peer.
MOSH differs from MIX in two ways:

- Subscriber interest travels only toward publishers. MIX advertises each relay's subscribers to every relay and pushes Objects along trees built from them.
- Relays exchange ordinary MOQT requests and Objects, so they cache them and serve FETCH and fills. MIX forwards Objects on a separate data session, with forwarding state of its own.


# Negotiation {#negotiation}

An endpoint offers MOSH by sending the NODE_ID Setup Option in SETUP:

~~~
NODE_ID Setup Option {
  Option Type (vi64) = TBD1,
  Option Length (vi64),
  Node ID (vi64),
  Boot ID (vi64),
  Link Cost (vi64),
}
~~~

TBD1 is odd, because the option carries a length ({{moqt}}, Key-Value-Pair Structure).
MOSH is negotiated on a session when both endpoints send NODE_ID.
An endpoint MUST NOT send NODE_ID unless it forwards requests between sessions.

An endpoint MUST close the session with PROTOCOL_VIOLATION when NODE_ID carries a Node ID of 0 or a Link Cost of 0.
An endpoint SHOULD close the session when the peer's Node ID equals its own.
That usually means a Node reached itself through another address.

Link Cost is the cost of sending from the declaring Node to its peer ({{route-selection}}).
Each direction declares its own.
A receiver MAY use a locally configured value of at least 1 in place of the peer's Link Cost.

MOSH can be used with {{moqt}} draft 22.


## Scopes on a MOSH Session {#scopes}

One MOSH session between two Nodes carries the traffic of every Scope.
MOQT ties a session to one Scope, so on a MOSH session a track is identified by its Scope ID and its Full Track Name.
Names cross a MOSH session unchanged.

Each request between Nodes names its Scope in the MOSH_SOURCE parameter ({{mosh-source}}).
The Announcements track carries each Scope in its own Subgroup ({{announcements}}).
A publisher on a MOSH session MUST NOT give subscriptions in different Scopes the same Track Alias.

A Node assigns each session that is not a MOSH session to one Scope ID, by local configuration.


# Message Encoding {#encoding}

The Routes and Announcements tracks carry MOSH messages in Objects.
Each message is a Type followed by its fields:

~~~
MOSH Message {
  Type (vi64),
  Fields (..),
}
~~~

Every field is self-delimiting, so an Object can hold several messages back to back, and the last one ends with the Object.
A receiver MUST treat an unknown Type, or fields that do not match the Type's layout, as a malformed track.


## Snapshots and Changes {#snapshots}

Each Subgroup of these tracks carries one part of the publisher's state.
The Routes track has a single Subgroup, and the Announcements track has one per Scope.

The first Object of each Subgroup is a snapshot of that state: it holds every Route, or every Announcement, in force.
A snapshot holds only ROUTE or ANNOUNCE messages, and an empty snapshot is an Object with no messages.
Each later Object in the Subgroup holds one or more change messages.
Object IDs increase across all the Subgroups of a group in the order the publisher produces the Objects, so the track's Largest Object is the last one the publisher produced.

A publisher MAY start a new group at any time, for example once the changes outgrow the snapshots.
A track can also stay in one group indefinitely.
The publisher of each of these tracks sets the DYNAMIC_GROUPS Track Property to 1, so that a subscriber can ask for a new group with NEW_GROUP_REQUEST.

A receiver replaces its copy of a Subgroup's state with the Subgroup's snapshot in each new group, then applies the Subgroup's changes in Object ID order.
It recognizes a snapshot in either of two ways:

- A subgroup stream with the FIRST_OBJECT bit set starts with the Subgroup's first Object ({{moqt}}, Subgroups).
- In a FETCH or fill fetch stream that starts at Object 0 of the group, the first Object with a given Subgroup ID is that Subgroup's first Object, unless a gap marked as unknown comes before it.
  This holds when the FETCH selects Subgroups with SUBGROUP_FILTER, because that filter removes only the Objects of other Subgroups.

A receiver that awaits a fill holds the Objects that arrive on subgroup streams until the fill ends, and then applies them.
Each Subgroup's changes then apply after the snapshot that the fill delivers.

The publisher does not set a delivery timeout on these tracks, and subscribers, including Nodes that subscribe upstream, do not send one.
A receiver discards the Objects of a Subgroup from a group older than the group of the snapshot it last applied for that Subgroup.
A receiver loses continuity in a Subgroup when a stream carrying the Subgroup's current group is reset before its end, when a fill fails, or when a change arrives before the Subgroup's snapshot from the same group.
It keeps its copy, without applying later changes, until a snapshot replaces it.
On the Routes track, it asks for a new group with NEW_GROUP_REQUEST.
On an Announcements track, it asks for the current group again with a REQUEST_UPDATE that carries FILL_PARAMETERS ({{announcements-track}}).


# Routes {#routes}

## The Routes Track

Each Node publishes a session-level track named (".session", "mosh") and "routes" on every MOSH session.
Each endpoint of a MOSH session subscribes to the peer's Routes track as soon as MOSH is negotiated.
Nodes do not forward it to another session, because it is a session-level track ({{moqt}}, Session-Level Tracks and Namespaces).
Its content belongs to that session alone.

The Routes track has a single Subgroup, with Subgroup ID 0.
The publisher starts a new group for each new subscription, and for each NEW_GROUP_REQUEST ({{snapshots}}).
The publisher SHOULD give the Routes track the highest priority on the session.
Priority orders what a sender writes, but every stream on the session shares the connection's flow-control limit.
Media that the receiver has not read can therefore hold back the Routes and Announcements tracks.
A receiver SHOULD keep reading, or reset, the streams that hold connection credit, so that control Objects can still be sent.


## Route Messages

~~~
ROUTE {
  Type (vi64) = 0x1,
  Hop Count (vi64),
  Hop (..) ...,
  Route Cost (vi64),
  Flags (8),
}

Hop {
  Node ID (vi64),
  Boot ID (vi64),
  Link Generation (vi64),
}
~~~

ROUTE gives the sender's best Route to the Node named in the first Hop, called the destination.
It replaces any earlier Route from the same sender to the same destination Node ID.

The path runs from the destination to the sender.
Each Hop names a Node and the Link Generation of the session on which that Node learned the Route.
The destination's own Hop has Link Generation 0.
Hop Count is between 1 and 32.
Route Cost is the sum of the Link Costs from the sender to the destination.

Flag 0x1 is Draining ({{draining}}).
Other flag bits MUST be 0.

~~~
ROUTE_DONE {
  Type (vi64) = 0x2,
  Node ID (vi64),
}
~~~

ROUTE_DONE withdraws the sender's Route to the named Node.

~~~
TOPOLOGY_CHANGE {
  Type (vi64) = 0x3,
  Entry Count (vi64),
  Entry (..) ...,
}

Entry {
  Status (vi64),
  Node ID (vi64),
  Boot ID (vi64),
  [Link Generation (vi64)],
}
~~~

Status 0 is Link Down and carries Link Generation.
It reports that the named Node closed the session with that Link Generation.
Status 1 is Draining and omits Link Generation ({{draining}}).
TOPOLOGY_CHANGE reports an event rather than a change to the sender's Routes, so a receiver that joins at a new group does not see earlier ones.

ROUTE_DONE and TOPOLOGY_CHANGE appear only in changes.

A receiver MUST close the session with PROTOCOL_VIOLATION on a Hop Count of 0 or more than 32, on an unknown Status, or on a ROUTE whose last Hop does not carry the Node ID and Boot ID that the sender declared in NODE_ID.


## Route Selection {#route-selection}

A Node holds every Route its neighbors sent.
For each neighbor's Route, it computes a candidate:

- The path is the neighbor's path, followed by a Hop for this Node with the Link Generation of the session it arrived on.
- The cost is the Route Cost plus the neighbor's Link Cost, saturating at 2^62-1.

A Node MUST ignore a Route whose path contains its own Node ID.
A Node MUST ignore a Route with 32 Hops, because it cannot add its own.
A Route that a Node ignores, under these rules or under {{link-down}}, still replaces the neighbor's earlier Route to the destination, so the Node does not hold a usable Route to it from that neighbor.

For each destination, a Node selects the best candidate by these rules, in order:

1. The highest destination Boot ID, since a Node's newest run replaces its earlier ones.
2. A Route without the Draining flag.
3. The lowest cost.
4. The fewest Hops.
5. The lowest neighbor Node ID.

A Node selects a new best Route as soon as the candidates change.
It does not hold a Route back to wait for better ones.

Each Node also holds a Route to itself.
Its path is one Hop with the Node's own Node ID, Boot ID and Link Generation 0, and its cost is 0.


## Exporting Routes

A Node sends each neighbor its best Route to every destination, on the Routes track of their session.
It does not send a Route whose path contains the receiving neighbor's Node ID.
When the best Route to a destination changes, the Node sends the new Route.
It sends ROUTE_DONE when it loses its last Route to a destination, or when its best Route starts to pass through the receiving neighbor.


## Closed Sessions {#link-down}

When a MOSH session closes, each endpoint drops every Route it learned on that session.

The Node also tells the rest of the mesh which link failed.
It sends a TOPOLOGY_CHANGE with a Link Down entry, naming itself, its Boot ID and the session's Link Generation, to each neighbor.
Each receiver drops every Route that contains the named Hop, whichever neighbor sent the Route.
It then sends the entry to each of its other neighbors, once.

A Node remembers each closed Hop: its Node ID, Boot ID and Link Generation.
It ignores later Routes whose path contains a remembered Hop.
This keeps a delayed Route through the closed session from returning after the two Nodes reconnect, because the new session has a new Link Generation.
A Node MAY forget its oldest closed Hops to bound this memory.

The Link Down entry lets a Node drop alternate Routes through the failed link before the neighbors that sent them have withdrawn them.
Without it, the Node could switch through several of those Routes in turn.


## Draining {#draining}

A Node that sends GOAWAY on a MOSH session, or receives one, marks the draining Node.
It sends a TOPOLOGY_CHANGE with a Draining entry for that Node to each neighbor, once.
Each receiver sets the Draining flag on every Route through the named Node, and forwards the entry to its other neighbors, once.
A draining Route ranks below every other Route, but stays usable.
The Draining state ends when the Node's Boot ID changes or every Route through the Node is gone.


# Announcements {#announcements}

## The Announcements Track {#announcements-track}

Each Node publishes one track named (".mosh", Node ID, Boot ID) and "announcements".
Node ID and Boot ID each appear as 8 bytes in network byte order.
The track lists the Node's Announcements.

A Node announces:

- each Track Namespace that an attached publisher published with PUBLISH_NAMESPACE, and
- each track that an attached publisher sent with PUBLISH.

A Node does not announce what it learned from other Nodes, what it caches, or what it resolved for a subscriber.
An Announcement states that the Node can serve requests under it.
It does not state that a particular track exists.

The track has one Subgroup per Scope, and the Subgroup ID is the Scope ID.
Each group has a Subgroup for every Scope the Node has served since it started, including Scopes without Announcements, whose Subgroups start with an empty snapshot.
A Node that stops serving a Scope sends ANNOUNCE_DONE for each Announcement in it, and keeps the Subgroup empty from then on.
A subscriber therefore finds a Subgroup in every group for each Scope it has seen from the Node.

The publisher starts a new group only on its own schedule ({{snapshots}}).
It SHOULD start one once the changes in the current group outnumber the Announcements in its snapshots.
It answers a FETCH for its current group with the Objects it sent in that group.

Every Node subscribes to the Announcements track of each Node it holds a Route to.
It needs each Subgroup's snapshot ({{snapshots}}).
It subscribes with a LOCATION_FILTER of Relative Start with StartGroup 1, and with FILL_PARAMETERS.
The subscription starts at the beginning of the current group.
The fill delivers the group's earlier Objects from the nearest Node that caches them, or from the publisher.
A subscriber does not send NEW_GROUP_REQUEST, so a new subscriber does not make the publisher start a group.

A Node needs only the Subgroups of the Scopes it serves.
When its peer allows Range Filters with MAX_FILTER_RANGES, it subscribes with a SUBGROUP_FILTER that selects those Scope IDs.
Otherwise it subscribes without a filter and ignores the other Subgroups.

A Node that aggregates subscriptions to an Announcements track combines the filters of its downstream subscribers on its upstream subscription ({{moqt}}, Subscriber Interactions).
When it widens the upstream filter with REQUEST_UPDATE, it includes FILL_PARAMETERS for the current group, so it receives the snapshots of the Subgroups it added.

Requests for the Announcements track are routed by the Node ID in its namespace, along the Route to that Node ({{forwarding}}).
A Node unsubscribes when it no longer holds a Route to the Node, or when the Route names a different Boot ID.

The Announcements tracks and the Routes track are for Nodes only.
A Node rejects, with DOES_NOT_EXIST, a request for a track under ".mosh" or for the Routes track that arrives on a session that is not a MOSH session.
It rejects PUBLISH_NAMESPACE and PUBLISH under ".mosh" on such sessions, and it does not announce a name under ".mosh".


## Announcement Messages

~~~
ANNOUNCE {
  Type (vi64) = 0x10,
  Kind (8),
  Track Namespace (..),
  [Track Name Length (vi64),
   Track Name (..)],
  Source Cost (vi64),
}

ANNOUNCE_DONE {
  Type (vi64) = 0x11,
  Kind (8),
  Track Namespace (..),
  [Track Name Length (vi64),
   Track Name (..)],
}
~~~

Kind 0 announces a Track Namespace and omits the Track Name.
Kind 1 announces a single track.
Track Namespace uses the Track Namespace structure of {{moqt}}.

Each message applies to the Scope of the Subgroup that carries it.
ANNOUNCE adds an Announcement, or replaces the Source Cost of an existing one with the same Kind and name.
ANNOUNCE_DONE removes one.

Source Cost is the cost of serving from this source.
A live publisher's Node announces 0.
A Node MAY announce a higher cost for content it produces on demand, such as a standby transcoder, and lower it once the content is live.
A Node does not lower a Source Cost because it caches or relays the content.


## Losing a Source Node

When a Node loses every Route to a Source Node, it holds that Node's Announcements for a short time before removing them.
During the hold, the Node ranks those Announcements below every reachable one and keeps existing subscriptions.
New requests that resolve only to them wait or fail.
A hold of 800 milliseconds is RECOMMENDED: about the time a reroute takes across 32 Hops.
If a Route to the Source Node returns with the same Boot ID before the hold ends, the Node keeps the Announcements.

When a Source Node's Boot ID changes, the Node drops the Announcements of the earlier Boot ID once it holds the new Boot ID's snapshots.


# Request Routing {#requests}

## MOSH_SOURCE Parameter {#mosh-source}

~~~
MOSH_SOURCE Parameter {
  Parameter Type (vi64) = TBD2,
  Length (vi64),
  Node ID (vi64),
  Boot ID (vi64),
  Scope ID (vi64),
}
~~~

MOSH_SOURCE names the Source Node that a request is for, and the Scope of the requested name.
It MAY appear only in SUBSCRIBE, FETCH and TRACK_STATUS.
Every such request sent on a MOSH session carries it, except requests for a session-level track or an Announcements track, which do not.
An endpoint MUST close the session with PROTOCOL_VIOLATION when such a request lacks it.
It MUST NOT appear on a session that did not negotiate MOSH.


## Resolution {#resolution}

A Node resolves a request that arrives without MOSH_SOURCE, other than a request for a session-level track or an Announcements track.
That includes every request from a session that is not a MOSH session.
It considers the Announcements and attached publishers in the request's Scope:

1. Only the longest matching name counts.
   A track Announcement matches its Full Track Name exactly.
   A namespace Announcement or publisher matches every name in its namespace or beneath it.
2. Sources that the Node cannot reach rank last.
3. Draining sources rank next to last.
4. Among the rest, the lowest total cost wins.
   The total cost is the cost of the Route to the Source Node plus the Source Cost.
   An attached publisher's total cost is its Source Cost.
5. An attached publisher wins a tie with a remote Source Node.
6. Remaining ties go to the lowest rendezvous hash: 64-bit FNV-1a over the Full Track Name, followed by the Source Node ID as 8 bytes in network byte order.
   Every Node then picks the same source for a given track, and the tracks of a pool of equal sources spread across the pool.

A refusal is final.
A Node does not retry a refused request at a shorter prefix or at another source.
To shed load, a source withdraws its Announcement or raises its Source Cost.


## Forwarding {#forwarding}

After resolving a request to a remote Source Node, the Node adds MOSH_SOURCE and sends the request to the next Node on its Route to the Source Node.

A Node does not resolve a request that carries MOSH_SOURCE again.
Instead:

- If MOSH_SOURCE names this Node and its current Boot ID, the Node serves the request from its attached publishers in the named Scope.
- If MOSH_SOURCE names another Node, the Node forwards the request, with the same MOSH_SOURCE, along its Route to that Node.
- If MOSH_SOURCE names this Node with another Boot ID, or names a Node this Node cannot reach, the request fails with DOES_NOT_EXIST.

A Node MUST NOT forward a request back on the session it arrived on.

A Node serves a request that names a Source Node only with that Node's Objects: from a subscription of its own toward the same Source Node, or, at the Source Node, from its attached publishers.
Otherwise two Nodes that each merge several sources of a track ({{several-sources}}) could keep each other's copy alive after every source ended it.

Requests for an Announcements track carry the Node ID and Boot ID in the track's namespace, and Nodes forward them the same way without MOSH_SOURCE.


## Several Sources of a Track {#several-sources}

Within a Scope, tracks with the same Full Track Name carry the same Objects ({{moqt}}, Scope).
A publisher that moves to another Node, and a second publisher of the same track, MUST use the same Group and Object IDs for the same content.

A Node MAY subscribe toward more than one Source Node for a track, and merge their Objects as a relay merges several publishers of a track ({{moqt}}, Multiple Publishers).
It keeps one subscription per Source Node, each with its own MOSH_SOURCE.
In the same way, when its Route to a Source Node moves to another neighbor, it can subscribe along the new Route before it ends the subscription on the old one.
Either way the Objects continue when one subscription ends, so a publisher that moves to another Node keeps its subscribers if the two overlap.

A PUBLISH_DONE with status TRACK_ENDED on a subscription toward a Source Node means that the source ended the track.
Any other status means that the path failed.
After a path failure, the Node subscribes again along its current Route to the Source Node, or toward another source of the track, and ends its own downstream subscriptions only when it does not find one.


## Subscribers Before Publishers

A subscriber can arrive before any source announces its track.
The first Node holds such a SUBSCRIBE for the RENDEZVOUS_TIMEOUT the subscriber asked for, capped by local policy.
Announcements reach every Node, so the first Node learns when a source appears, and then resolves and forwards the request.
A Node does not send such a request toward other Nodes before a matching Announcement arrives.


## Namespace Subscriptions

A Node answers SUBSCRIBE_NAMESPACE from its attached publishers and from the Announcements it holds in the subscriber's Scope.


## Tracks Sent with PUBLISH

A Node answers SUBSCRIBE_TRACKS with PUBLISH for each matching track of its attached publishers, and for each matching track that a track Announcement in the subscriber's Scope names.
It sends one PUBLISH per Full Track Name, and picks the Source Node by Resolution ({{resolution}}).
For a track Announcement, the Node first subscribes toward the Source Node ({{forwarding}}) with the FORWARD value of the SUBSCRIBE_TRACKS, unless it already receives the track from upstream.
Once SUBSCRIBE_OK arrives, it sends PUBLISH with the Track Properties from SUBSCRIBE_OK and its own Largest Object for the track.
If the subscription fails, the Node sends PUBLISH_SKIPPED for the track.
The Node does the same for a matching track Announcement that arrives later.
It pauses and resumes the upstream subscription as a relay does for any track ({{moqt}}, Relays).


## Messages Between Nodes

Nodes MUST NOT send SUBSCRIBE_NAMESPACE, PUBLISH_NAMESPACE, SUBSCRIBE_TRACKS or PUBLISH to each other on MOSH sessions.
A Node that receives one of them on a MOSH session rejects it with NOT_SUPPORTED.
The Announcements tracks carry what those messages would.
Objects move between Nodes only on the Routes and Announcements tracks, and on requests routed toward a Source Node.


# Measuring Link Cost

This section is informative.

A Node declares its Link Cost once, in SETUP, before it can measure the session.
A receiver MAY instead use a value derived from the session's measured round-trip time, such as its smoothed RTT in milliseconds, in place of the declared Link Cost ({{negotiation}}).
When that value changes, the receiver selects Routes again and sends the ones that changed.
To keep Routes from moving with every sample, a receiver can change the value only when it moves past a threshold, and no more often than a minimum interval.


# Implementation Status

This section records known implementations and is to be removed before publication.

- [openmoq/moqx](https://github.com/openmoq/moqx): a C++ relay on moxygen.
  A first implementation, covering negotiation, the Routes and Announcements tracks, routing SUBSCRIBE, FETCH and TRACK_STATUS, and PUBLISH for SUBSCRIBE_TRACKS, is in progress.
  It does not implement Range Filters or Draining yet.


# Security Considerations

Node IDs are declared, not proven.
A Node SHOULD negotiate MOSH only with peers it authenticated, for example with mutual TLS, and trusts with every Scope on the session.
A peer can attract traffic by announcing low costs or short Routes, and can then drop it.
Because Route selection prefers the highest Boot ID, a Node can take over another Node's traffic by sending Routes to that Node ID with a higher Boot ID.
A Node can also send Link Down entries for links it is not on, and so drop Routes across the mesh.
Every Node in a mesh can therefore disrupt all of it, and a mesh is only as trustworthy as its least trustworthy Node.
Authorization decisions MUST NOT depend on Node IDs.

Routes reveal the mesh's topology and Boot IDs reveal restart times.
A Boot ID that is not a timestamp hides the restart time.

A Node SHOULD bound the number of Routes, Announcements and held requests it keeps, and close sessions that exceed those bounds.
A namespace Announcement can attract requests for any name beneath it, so a Node SHOULD bound the work such requests cause.


# IANA Considerations

This document requests the following registrations.

## MOQT Setup Options

| Value | Name | Reference |
|:------|:-----|:----------|
| TBD1 | NODE_ID | This Document |

## Message Parameters

| Value | Name | Reference |
|:------|:-----|:----------|
| TBD2 | MOSH_SOURCE | This Document |

## Reserved Track Namespaces

This document reserves the Track Namespace whose first field is ".mosh".
{{moqt}} requires registration for reserved namespaces but does not create a registry for them yet.

## Session-Level Tracks

| Track Namespace | Track Name | Description | Change Controller | Reference |
|:----------------|:-----------|:------------|:------------------|:----------|
| mosh | routes | A Node's Routes for one neighbor | IETF | This Document |

MOSH message Types, Statuses, Kinds and Flags do not have a registry yet, because a receiver cannot skip an unknown message (see Open Issues).


--- back

# Open Issues
{:numbered="false"}

- Provisional values: implementations use NODE_ID = 0x30D51 and MOSH_SOURCE = 0x30D53 until IANA assigns them.
- Kind and Source Cost could move from the ANNOUNCE payload into Object Properties. A snapshot Object holds many Announcements, so a snapshot would then take one Object per Announcement.
- Messages carry no Length, so a receiver cannot skip a Type it does not know. A range of Types whose first field is a length would let later versions add messages that older receivers skip.
- The rendezvous hash needs a byte encoding of the Full Track Name. The implementation hashes each Track Namespace Field followed by a 0 byte, then the Track Name.
- Names under discussion: Route Cost, Source Cost and MOSH_SOURCE.
- Link Cost has a minimum of 1, so every Hop adds cost and a longer Route ranks strictly worse. A free link would need path length to break ties among equal-cost Routes.
- A preference that ranks ahead of cost, like moq-lite's Priority, is not defined yet.
- Links between operators: Routes reveal topology, so such links might carry Announcements without Routes, with a list of the Nodes an Announcement crossed to prevent loops. Upstream-only links, which do not carry traffic between two upstreams, also belong here.
- {{moqt}} asks a relay to subscribe to every matching publisher (Relays). Resolution picks one source, and {{several-sources}} lets a Node add more. How many sources a Node subscribes toward, and how it picks them beyond the first, is not defined yet.
- A publisher that moves with a gap between its two runs loses its subscribers, because the Node ends their subscriptions when it has no source. The Node could hold them for a while instead.
- Snapshot recognition in a FETCH or fill does not survive Range Filters. With a Range Filter, {{moqt}} reads an unmarked gap as Objects of unknown state, so a receiver cannot tell a snapshot from a change whose predecessors were lost. A Sequence number at the start of each Object (0 for the snapshot, then one more per change) would find snapshots and gaps on any transport, and would replace the FIRST_OBJECT and fetch rules.
- Every Node holds a Route to every other Node and mirrors every Announcement in the mesh. Regions could bound that state. A border Node belongs to a regional mesh and to a mesh of border Nodes. It announces its region's names upward as its own, so the upper mesh sees only border Nodes, and a region's churn stays inside it. A configured summary could replace many names with one prefix, such as ("meetings", "eu") for each ("meetings", "eu", id) in the region. The border Node would announce the prefix while at least one name under it exists in the region. Longest-prefix resolution still prefers a more specific Announcement from elsewhere.
- A refusal from a Node that has no Route, or that holds a stale Boot ID, looks final to the first Node. A non-zero Retry Interval in REQUEST_ERROR could mark it as a routing failure, after which the first Node resolves again.
- MOSH_SOURCE does not carry a hop budget, so a request can loop while Routes converge.
- Draining starts on GOAWAY, which is per session. A Node could instead set the Draining flag on its own Routes.

# Acknowledgments
{:numbered="false"}

Luke Curley designed the moq-lite relay routing and the MoQ Cluster extension that most of MOSH's routing follows ({{related}}).
The moq-fabric authors contributed Scope IDs.
The topology change notification came from discussions with Tim Evens.
