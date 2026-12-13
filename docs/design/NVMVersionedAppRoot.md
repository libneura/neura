# Versioned App root staging profile

The full [scheduler and service runtime](../runtime/NVM.md) distinguishes a
long-lived service's root scope and owned state from bounded request scopes. An
ordinary SDK `Std.App.Context.serve` remains one-shot; making its current
request exchange accept a second request would not establish a safe state or
lifetime model.

`VersionedAppRoot` is an internal reference-tier prerequisite, not the
production service mode. Its owner interleaves independent SDK App
executions, each with private globals, heap, App exchange and task tree.
It retains one explicitly selected signed 64-bit value under schema 1 and a
monotonic revision, independently of any request execution. Providers receive
only a copied snapshot and a private draft, never a pointer back to the live
state. The request-isolated NWM2 host retains its existing serial
allowlist; it does not activate these bindings or accept this scoped image.

A request can read its copy and stage one replacement through the exact
typed test bindings. Successful application-visible publication is
linearized on the root owner after a whole request execution and its
structured child tasks have completed, a buffered 2xx reply exists, and the
deadline, drain, cancellation and original revision still permit it. The
new revision and selected value then become visible to subsequent scopes.
A concurrent stale draft is reported as an explicit conflict, without
automatic retry or release of its buffered success. Failed or revoked work
cannot modify the selected value. Read-only scopes can return their
admission snapshot without changing its revision. The state is in-process
only; restarting this staging root does not persist or automatically
recover its data.

Admission reserves finite retained capacity for one scope and records a
request/response storage allowance and scoped logical heap, child-task,
queued-message and pending-provider caps. The existing VM enforces steps and semantic resource
limits per execution. Quotas stay charged through completion until the
embedding owner consumes the result or destroys its scope. These logical
limits are not a substitute for physical process, memory or connection
enforcement. All root operations require the construction thread and check that owner
explicitly; the embedding loop must continue stepping to service deadlines. There
is no I/O reactor, durable state, parallel execution, streaming, shared App
heap or external effect transaction contract in this profile.

The verification fixture builds a genuine SDK App that spawns a structured
child and sees only the explicitly selected state survive. Its two typed
host declarations live in a temporary test-only standard-library overlay;
ordinary source cannot declare that ABI and no SDK or public host is changed.
Tests cover conflicting scoped drafts, cancellation after staging, deadline
and drain, budget exhaustion, stale/cross-root identity, retained response
credits, and exact locally isolated App replies. This does not make the full
M7 lifecycle production-ready.
