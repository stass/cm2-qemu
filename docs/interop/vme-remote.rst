.. SPDX-License-Identifier: GPL-2.0-or-later

..
   Copyright (c) 2026, Stanislav Sedov <stas@deglitch.com>

=================================
vme-remote Protocol Specification
=================================

.. contents:: Table of Contents

Introduction
============

The vme-remote protocol connects a VME bus modeled in one program to a
VME slave modeled in another. The *client* owns the bus and its time.
It forwards each bus cycle that falls in the slave's window, stamped
with the time at which the cycle starts. The *server* models the slave.
It performs the cycle and answers with the cycle's result, the time at
which the cycle completes, and the interrupt levels the slave requests
at that time. QEMU's ``vme-remote`` device is a client. Any program
that models a VME slave can be a server.

The protocol serves lockstep co-simulation. The client speaks first and
the server only answers, so the slave's interrupt requests reach the
client only at points the client chooses, in the order of the replies.
The client's guest does not run while a frame awaits its reply, so the
server's host time never shows in the guest. A guest that makes no
access still meets the server once per *quantum* of virtual time,
through a frame that carries no cycle. Both sides check bounds on every
time they exchange, so a fault on either side ends the exchange instead
of letting one side run far ahead of the other.

Terms
-----

Client
  The program that owns the VME bus, its clock and its guest. It sends
  HELLO, ACCESS, YIELD, DETACH and BYE.

Server
  The program that models the VME slave and answers HELLO with
  HELLO_REPLY and each ACCESS and YIELD with REPLY.

Stamp, completion
  The time on the client's clock at which a bus cycle starts, and the
  time at which it ends. The server computes the completion.

Delivery point
  A moment at which the slave's interrupt requests reach the client:
  the completion of a synchronous ACCESS, or a YIELD.

Quantum
  The interval of virtual time after which the client yields when it
  has met no other delivery point.

Last completion, last reply
  The latest completion of any cycle the client has forwarded, and the
  completion of the latest REPLY (section `Time rules`_).

Credit
  How many writes the client may *post*, that is send without waiting
  for a reply, before its next synchronous frame. The server grants it
  in every reply.

Disconnected image
  The read values the client serves for the window once the exchange
  has ended. The server gives them in HELLO_REPLY.

Transport
=========

The protocol runs over one reliable, ordered byte stream between the
client and the server, such as a connected UNIX or TCP stream socket.
In QEMU it is a socket character device: one that ``-chardev socket``
creates on an inherited descriptor (``fd=``), on a UNIX socket path, or
on a TCP address. The connection exists before the client sends
anything; QEMU's device needs it when QEMU creates the device.

One connection carries one exchange, from HELLO to its end. Neither
side reconnects: a client whose connection fails never writes to it
again, even when its transport offers a new connection. No descriptor
and no other out-of-band data travels on the connection.

Frames
======

All integers are little-endian. Every time field is an unsigned 64-bit
count of nanoseconds of the client's virtual time. A stamp, HELLO's
``start_ns`` and BYE's ``final_ns`` are below 2^62, and HELLO's
``quantum_ns`` and ``bus_timeout_ns`` are at most 2^60, so a stamp plus
a quantum plus a bus timeout, the largest sum the rules form, stays
below 2^63 and fits QEMU's signed clock. Every frame is a 16-byte header
followed by a payload whose size the frame type fixes, so the length of
every frame is known from its type alone.

A ``data`` field holds the bytes of a cycle as a number: within the
cycle's width, the byte at the lowest VME address is the most
significant, as in VME's byte order, where a 4-byte cycle carries its
lowest address on D31-D24. The number is zero-extended to 32 bits.

Header
------

======  ====  ======  =====================================================
Offset  Size  Field   Rule
======  ====  ======  =====================================================
0       4     magic   the bytes ``V``, ``M``, ``E``, ``R``
                      (0x56 0x4D 0x45 0x52)
4       1     type    one of the frame types below
5       1     flags   bit 0 POSTED (an ACCESS that writes, minor 1 only);
                      bit 1 PAUSE (a REPLY to a YIELD that carried PAUSABLE
                      only); bit 2 PAUSABLE (YIELD only); bit 3 RESUME
                      (HELLO only, section `Resuming`_); every other bit
                      zero. HELLO's flags are not checked by this rule:
                      the server accepts or refuses them as a parameter
                      (section `Versioning`_)
6       2     length  the total frame length, equal to the type's size
8       8     seq     the client numbers its frames 1, 2, 3, ... per
                      connection, with no gap, every type included; a
                      frame from the server carries the number of the
                      frame it answers
======  ====  ======  =====================================================

Frame types
-----------

The client sends HELLO once, first; then ACCESS and YIELD frames;
DETACH when it rejects a reply; and BYE when it exits. The server
answers HELLO with HELLO_REPLY, and each ACCESS but a posted one and
each YIELD with one REPLY. DETACH and BYE get no answer. At most one
frame awaits an answer at any time, and the server sends nothing else.
After a DETACH, or after a REPLY with status DISCONNECT, the client
sends nothing but BYE.

===========  =====  ================  ====
Type         Value  Direction         Size
===========  =====  ================  ====
HELLO        0x01   client to server  112
ACCESS       0x02   client to server  40
YIELD        0x03   client to server  24
DETACH       0x04   client to server  32
BYE          0x05   client to server  24
HELLO_REPLY  0x81   server to client  296
REPLY        0x82   server to client  40
===========  =====  ================  ====

HELLO
-----

HELLO states the protocol version the client speaks and the parameters
it runs with, so that the server can check them against the slave it
models.

======  ====  ==============  ==============================================
Offset  Size  Field           Rule
======  ====  ==============  ==============================================
16      2     major           the major version the client speaks, 1 in
                              this version
18      2     minor           the highest minor version the client
                              implements, 0 or 1 for version 1.1; a higher
                              minor than the server's is not an error,
                              since the exchange runs at the lower of the
                              two
20      4     instruction_ns  the time one guest instruction advances the
                              client's clock, in nanoseconds, when the
                              client counts instructions; 0 when it does
                              not
24      8     am_mask         bit n set: the window answers address
                              modifier n; nonzero
32      4     base            the first VME address of the window, a
                              multiple of 4
36      4     size            the window's size in bytes: nonzero, and
                              base plus size at most 2^32
40      8     bus_timeout_ns  the period of the client bus's timer: a cycle
                              that no slave ends completes this long after
                              its start; nonzero, at most 2^60
48      8     quantum_ns      the yield interval: nonzero, at most 2^60
56      8     start_ns        the time from which the exchange runs, below
                              2^62: the client's clock when it sends HELLO,
                              or with RESUME the time of the delivery point
                              it resumes from
64      48    version         the client's version string: printable ASCII
                              (0x20 to 0x7E), padded with NUL bytes, with
                              no NUL when it fills all 48 bytes; free text
                              for diagnostics and records, which neither
                              side interprets and a server never refuses
======  ====  ==============  ==============================================

HELLO_REPLY
-----------

HELLO_REPLY accepts or refuses the exchange and hands the client the
disconnected image.

======  ====  =============  ===============================================
Offset  Size  Field          Rule
======  ====  =============  ===============================================
16      2     major          the major version the server speaks; with
                             status 0, HELLO's major
18      2     minor          with status 0 or 2, the lower of the two
                             minors; with status 1, the highest minor the
                             server speaks under the major it reports, so
                             a client of another major learns a version
                             the server speaks
20      1     status         0 accepted; 1 the server does not speak
                             HELLO's major version; 2 the server does not
                             accept the value of the HELLO field at offset
                             ``field``
21      1     field          with status 2, the offset in HELLO of the
                             first field, in offset order, whose value the
                             server does not accept: 5 (the flags), 20, 24,
                             32, 36, 40, 48 or 56; otherwise 0
22      1     irq            the interrupt levels the slave requests at
                             ``start_ns``: bit L-1 for level L, bit 7 zero
23      1     nwindows       the posting windows that follow, 0 to 8; 0
                             under minor 0
24      1     nimage         the entries of the disconnected image that
                             follow, 0 to 16
25      3     reserved       zero
28      4     credit         the initial posting credit, at most 65,535; 0
                             under minor 0
32      4     image_default  the value of a disconnected read that no entry
                             matches
36      4     reserved       zero
40      64    windows        8 entries of {base u32, size u32}: each used
                             entry nonempty and inside the window; unused
                             entries zero
104     192   image          16 entries of {mask u32, match u32, value
                             u32}; unused entries zero
======  ====  =============  ===============================================

In a reply of major 1 with a status other than 0, every field after
``field`` is zero. A client reads a reply of another major, which only
status 1 allows, up to ``field``, because the rest of its layout belongs
to that major. After a refusal the server closes the connection. A
client that is refused, or that finds HELLO_REPLY invalid, runs no
exchange. QEMU's device then reports the status and the field, or the
rule the reply breaks: it fails to realize, or, when it resumes, it
serves an empty image (section `QEMU's client`_).

ACCESS
------

ACCESS is one VME cycle.

======  ====  ========  ====================================================
Offset  Size  Field     Rule
======  ====  ========  ====================================================
16      8     stamp_ns  the cycle's start on the client's clock: at least
                        the last completion and at most one quantum after
                        the last reply
24      1     kind      1 READ, 2 WRITE, 3 IACK (interrupt acknowledge),
                        4 RESET (bus reset)
25      1     width     READ and WRITE: 1, 2 or 4; IACK: 1; RESET: 0
26      1     am        READ and WRITE: an address modifier in
                        ``am_mask``; otherwise 0
27      1     level     IACK: 1 to 7; otherwise 0
28      4     address   READ and WRITE: aligned to ``width``, with the
                        whole access inside the window; otherwise 0
32      4     data      WRITE: the data (section `Frames`_); otherwise 0
36      4     reserved  zero
======  ====  ========  ====================================================

The client forwards an IACK only for a level at which the server's
latest reply requests an interrupt; an interrupter that requests no
level passes its acknowledge on, which the client does without a frame.
A server answers an IACK at a level it does not request as it answers
any IACK that none of its interrupters claims: with PASS.

YIELD
-----

YIELD is a delivery point with no cycle. Its PAUSABLE flag says that
the client can stop its guest there without running another guest
instruction or sending another frame (section `Pausing`_).

======  ====  ========  ====================================================
Offset  Size  Field     Rule
======  ====  ========  ====================================================
16      8     stamp_ns  exactly one quantum after the last reply
======  ====  ========  ====================================================

DETACH
------

DETACH tells the server that the client rejected a reply and stopped
forwarding.

======  ====  ========  ====================================================
Offset  Size  Field     Rule
======  ====  ========  ====================================================
16      8     stamp_ns  the stamp of the frame whose reply the client
                        rejects, so it lies within the bounds as they stood
                        before that reply: at least the last completion
                        before it and at most one quantum after the reply
                        before it
24      1     reason    1 a field rule; 2 the sequence number; 3 a
                        completion that breaks its rule: outside the range
                        from the stamp to the stamp plus
                        ``bus_timeout_ns``, other than the stamp where the
                        REPLY's rule requires the stamp, or other than the
                        stamp plus ``bus_timeout_ns`` with TIMEOUT; 4
                        PAUSE on a reply to a frame other than a YIELD
                        that carried PAUSABLE
25      7     reserved  zero
======  ====  ========  ====================================================

BYE
---

BYE is the client's last frame, sent when it exits normally.

======  ====  ========  ====================================================
Offset  Size  Field     Rule
======  ====  ========  ====================================================
16      8     final_ns  the client's clock at exit, below 2^62, capped
                        and raised as below
======  ====  ========  ====================================================

**What the client sends.** While the exchange runs, the client caps its
clock at the next yield's time, one quantum after the last reply. A
client that counts instructions runs its yield timer only between
instructions, so its clock can pass that time by less than one guest
instruction before the yield goes out, and the client can exit in
between. It then raises the result to its *floor*: the latest completion
of any cycle forwarded on the connection, a posted write's and a
DISCONNECT's included, or the stamp of a DETACH it sent, if later. A
client whose result would be 2^62 or later has run out of time and sends
no BYE (section `Time rules`_).

**What the server checks.** While it still serves, ``final_ns`` lies
from the last completion to one quantum after the last reply. After it
has ended the exchange with DISCONNECT, or received DETACH, the guest
may have run on, so it checks only that ``final_ns`` is at least the
latest of the latest completion it sent, a DISCONNECT's included, the
stamp of the latest posted write it accepted, and the DETACH's stamp. A
reply that the DETACH rejects does not count, since the client did not
apply it. The client's floor is never below that: posted writes that the
server dropped after it ended the exchange (section
`Ending the exchange`_) can only raise the client's floor.

REPLY
-----

REPLY answers ACCESS or YIELD.

======  ====  =============  ===============================================
Offset  Size  Field          Rule
======  ====  =============  ===============================================
16      8     completion_ns  from the stamp to the stamp plus
                             ``bus_timeout_ns``; equal to the stamp for
                             YIELD, RESET, DISCONNECT and an IACK that
                             passes
24      1     status         0 OK, 1 BERR, 2 TIMEOUT, 3 PASS, 4 DISCONNECT;
                             READ and WRITE allow 0, 1, 2 and 4, IACK 0, 3
                             and 4, YIELD and RESET 0 and 4
25      1     irq            the interrupt levels the slave requests at
                             ``completion_ns``: bit L-1 for level L, bit 7
                             zero; zero with DISCONNECT
26      2     reserved       zero
28      4     data           READ with status OK: the data (section
                             `Frames`_); IACK with status OK: the vector,
                             below 0x100; otherwise 0
32      4     credit         the writes the client may post before its next
                             synchronous frame, at most 65,535; 0 under
                             minor 0 and with DISCONNECT
36      4     reserved       zero
======  ====  =============  ===============================================

OK completes the cycle; for READ and IACK, ``data`` is valid. BERR is
the slave's bus error. TIMEOUT means that the slave did not end the
cycle: it completes exactly ``bus_timeout_ns`` after the stamp, where
the client's bus timer aborts it. PASS is an IACK that no interrupter of
the slave claims, so the client offers it to the next interrupter on
its bus. DISCONNECT means that the server has ended the exchange
(section `Ending the exchange`_).

Time rules
==========

Two times anchor the rules. The *last completion* is the latest
completion of any cycle the client has forwarded: a reply's completion,
or the stamp of a posted write. The *last reply* is the completion of
the latest REPLY, to an ACCESS or a YIELD. Without posting the two are
equal. HELLO's ``start_ns`` is the first value of both.

- An ACCESS is stamped no earlier than the last completion and no later
  than one quantum after the last reply. The client's bus serializes
  cycles: one starts no earlier than the previous one completed.
- A YIELD is stamped exactly one quantum after the last reply. Yields
  count from the last reply, because a posted write is not a delivery
  point.
- Every completion lies from its stamp to its stamp plus
  ``bus_timeout_ns``.
- A client whose next stamp, or whose BYE's ``final_ns``, would be 2^62
  or later has run out of time. It closes the connection instead of
  sending the frame (section `Ending the exchange`_).
- DETACH and BYE carry the client's clock under the bounds their
  sections give.

The bounds on DETACH and BYE follow from the yield rule: while the
exchange runs, no frame is stamped later than the next yield's time,
one quantum after the last reply. DETACH carries the stamp of the frame
whose reply it rejects, which kept the bounds when it was sent. BYE
carries the client's clock, which can pass that time by less than one
instruction, capped there (section `BYE`_).

A server checks every bound. A server that finds one broken ends the
exchange (section `Ending the exchange`_), so a client fault never makes
the slave run backwards or far ahead. The client checks every
completion likewise and rejects a reply whose completion lies outside
its range (DETACH reason 3).

Delivery points and interrupts
------------------------------

Each REPLY carries the levels on which the slave requests an interrupt
at the reply's completion. The client drives its bus's interrupt lines
with those levels from that time on, until a later reply changes them;
HELLO_REPLY's levels hold from ``start_ns``. A posted write is not a
delivery point and changes no level. So the slave's interrupt state
reaches the guest at the first delivery point at or after the time the
slave raised it, and in a total order with the replies. No frame carries
an interrupt that the server sends on its own.

Yields
------

The client sends a YIELD stamped one quantum after the last reply when
its clock reaches that time, and before any cycle that would start after
it. Every REPLY moves the next yield one quantum after its completion.
A running guest therefore meets a delivery point at least once per
quantum, and a guest that waits for the slave without touching the bus
still sees its interrupts.

Pausing
=======

A REPLY to a YIELD that carried PAUSABLE may carry PAUSE. PAUSE asks the
client to stop its virtual machine at that delivery point. A server uses
it to save its own state at a point where the client's state can be
saved too, so that the two can later be restored together.

The client sets PAUSABLE on a yield only when it can stop there without
running another guest instruction or sending another frame. On PAUSE it
stops its guest before the guest runs another instruction, and it holds
back the yields that fall due until the pause ends: when the guest
resumes, or when the client must send any other frame but BYE, such as
a bus reset's. It then sends the yields it held back, stamped by the
time rules, before any later frame. Whether the client sent any frame
but BYE after the PAUSE reply therefore tells the server whether the
client moved on from that delivery point.

PAUSE on a reply to any frame but a YIELD that carried PAUSABLE is a
reply the client rejects (DETACH reason 4).

Resuming
========

A client whose state a snapshot replaces closes the connection without a
frame (section `Ending the exchange`_), so that an exchange does not
outlive the client state it belongs to. A client restored into a new
process opens a connection of its own, which can go on from a delivery
point at which both sides saved their states during a pause. Its HELLO
then sets RESUME, and ``start_ns`` is the time of that delivery point,
the restored last reply. A server refuses with status 2 a RESUME it does
not expect, or a HELLO without the RESUME it expects, naming ``field``
5, and a ``start_ns`` other than the time of its saved state, naming
``field`` 56. The exchange then runs from ``start_ns``, and the client
first sends the yields it held back during the pause. How the two sides
know that their saved states belong together is theirs to decide.

Posting
=======

Under minor 1 the client may post a write: send it with the POSTED flag
and without waiting for a reply. A write posts only if all of these
hold:

- it is a WRITE of width 4;
- it lies wholly inside one posting window, which HELLO_REPLY gives;
- credit remains.

A posting window is a range of VME addresses inside the window, under
its address modifiers. The client spends one credit per posted write,
and each REPLY replaces the remaining credit. A posted write completes
at its stamp, which becomes the last completion; it moves neither the
last reply nor the next yield. A POSTED flag on a frame that breaks
these rules is a breach, which ends the exchange. Under minor 0 the
server sends no window and every credit is zero, so every write waits
for its reply.

The disconnected image
======================

The disconnected image is what the slave looks like once the exchange
has ended: the values its reads return, with no interrupt requested.
The server computes it before the guest runs and sends it in
HELLO_REPLY, so the client holds it before any failure can happen.

Once the exchange has ended, every cycle in the window completes at its
start, with no frame. A read at window offset ``o``, the VME address
minus ``base``, returns OK and the 32-bit value of the first entry for
which ``((o & ~3) & mask) == match`` holds, or ``image_default`` if no
entry matches; a narrower read takes the bytes of that value at
``o & 3`` in VME byte order, the lowest address on D31-D24, as on the
bus. A write and a bus reset have no effect. An IACK passes, because a
disconnected slave requests no interrupt.

Ending the exchange
===================

The exchange ends in one of three ways:

- The server answers a frame with DISCONNECT. The client answers that
  cycle, and every later one, from the disconnected image.
- The client rejects a reply that breaks a rule. It sends DETACH with
  the reason, then serves the disconnected image.
- The connection fails: end of file or a read or write error on either
  side; a malformed frame from the client, which the server answers by
  closing the connection, because the frame's sequence number cannot be
  trusted; or a client that closes it, because it has run out of time
  (section `Time rules`_) or because a snapshot has replaced its state
  (section `Resuming`_). The client serves the disconnected image and
  sends nothing more.

In each case the client releases its interrupt levels and serves the
image for the rest of its run. After DISCONNECT or DETACH it sends
nothing but BYE. A server that finds a well-formed frame breaking a
time rule or a posting rule ends the exchange, either with DISCONNECT,
in its reply to that frame or, after a posted write, in its reply to
the next frame that awaits one, or by closing the connection. Posted
writes that arrive after the server has ended the exchange and before
the client has read the DISCONNECT are dropped.

Versioning
==========

The major version changes when a frame's meaning or size changes. A
minor version gives meaning to flags and fields that are zero under
lower minors, and either side uses them only when both announced that
minor. Minor 0 is synchronous: every write waits for its reply. Minor 1
adds posting: the POSTED flag, the posting windows and nonzero credits.
A server accepts the majors it speaks and refuses others with status 1.
In every major version HELLO keeps its size and its ``major`` and
``minor`` fields, and HELLO_REPLY keeps its size and its fields up to
``field``, so a client that speaks another major gets a refusal rather
than a connection closed on a length the server does not expect.

**Modes.** Version 1.1 defines one mode, the lockstep exchange this
document describes, and one HELLO flag, RESUME, which no minor version
changes. A later minor version may define another mode, such as a
free-running mode for servers that model no time, requested by a HELLO
flag; HELLO's flags are where a mode goes. A server refuses a HELLO
that sets a flag it does not implement, with status 2 and ``field`` 5,
so a client that asks for a mode learns at once whether the server has
it. A flag is a requirement, not a preference: a refused flag ends the
exchange, which never falls back to a mode the client did not ask for.

Validation
==========

Both sides validate every field of every frame before they act on it:
the magic, the type, the exact length, the sequence number, the flags,
the reserved bytes and each field's rule, the time rules included. A
failure ends the exchange. Neither side tries to resynchronize, so a
stray or misframed byte can only end an exchange, never be acted on.
The protocol has no checksum: the transport delivers bytes reliably and
in order, and the field rules catch what a fault on either side
produces.

A HELLO value that is well formed but that the server cannot serve, such
as a window or a quantum other than the slave's, is not malformed: the
server refuses it with status 2 and names the field. The version string
is never refused; it is malformed only when it breaks its field rule.
A server checks HELLO in this order: the header; the major, which it
refuses with status 1 before it reads any other field, since another
major's fields follow other rules; every field rule, closing the
connection at the first break; and last the values it accepts, in
offset order, refusing the first it does not accept with status 2.

QEMU's client
=============

QEMU's ``vme-remote`` device implements the client on a VME bus. It runs
only with a deterministic virtual clock, either TCG with instruction
counting at a fixed rate and ``sleep=off`` (``-icount
shift=N,sleep=off``; ``shift=auto`` changes the rate as QEMU runs) or
the qtest accelerator, and with exactly one guest CPU. It sends
``instruction_ns`` 2^N under ``-icount shift=N``, N from 0 to 10, and 0
under the qtest accelerator. It sends HELLO while QEMU creates it. In a
QEMU that receives an incoming migration it waits until the migrated
virtual machine first starts, and then sends HELLO with RESUME if the
migrated device was paused, or closes the connection if not. A snapshot
loaded into a running QEMU, as ``loadvm`` and ``-loadvm`` load one,
closes the connection in the reset with which the load begins. QMP's
``xen-load-devices-state`` loads device state with no reset, which the
device does not see, so it falls outside the rule of section
`Resuming`_: an exchange it reaches goes on, and ends at the first cycle
that would start before the last completion. Until a HELLO_REPLY accepts
its HELLO, the device's image is empty: every read returns 0. Under the
qtest accelerator it sets PAUSABLE on no yield, since its yields then
come from the test's clock steps and not from the guest CPU. Its version
string is ``QEMU``, a space and QEMU's full version
(``QEMU_FULL_VERSION``, which holds the package version a build was
configured with), cut at 48 bytes, with each byte outside printable
ASCII written as ``?``.

The whole of QEMU waits while a frame awaits its reply, and the device
has no host-time timeout: the reply's host time never shows in the
guest, and a server that stops answering stops QEMU, which then ends
only by a signal that cannot be caught. A server must therefore not
wait on QEMU, such as on its monitor, while it holds back a reply.
