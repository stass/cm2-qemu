.. SPDX-License-Identifier: GPL-2.0-or-later

==========
vme-remote
==========

``vme-remote`` is a VME slave whose model runs in another program. It
answers one window of VME addresses on a VME bus, such as the bus
``vme.0`` of the SPARCserver 600MP machine (``-machine SS-600MP``), and
forwards every cycle in that window to a server over a socket. The
server performs the cycle and answers with its result, its completion
time and the interrupt levels the slave requests. The device is the
client of the vme-remote protocol, which :doc:`/interop/vme-remote`
specifies; any program that implements the server side of that
protocol can model the slave.

The exchange is lockstep: the device stamps each cycle with QEMU's
virtual clock, and the whole of QEMU waits while a cycle awaits its
reply, so the server's host time never shows in the guest. A guest that
makes no access still meets the server once per *quantum* of virtual
time.

Requirements
============

The device needs a deterministic virtual clock and exactly one guest
CPU. QEMU refuses to create it otherwise:

- the machine has one CPU (``-smp 1``);
- the clock counts instructions at a fixed rate with ``sleep=off``
  (``-icount shift=N,sleep=off``, N from 0 to 10), or QEMU runs the
  qtest accelerator. ``shift=auto`` changes the rate as QEMU runs, and
  with ``sleep=on`` an idle CPU's clock follows host time;
- the ``chardev`` property names a socket character device that is
  connected when QEMU creates the device. The device sends its first
  frame then, before QEMU's main loop runs, so a server that has not
  connected by then cannot connect in time. A listening character device
  must therefore wait for its client (``server=on,wait=on``), and a
  client that reconnects (``reconnect-ms``), which connects only once the
  main loop runs, is refused;
- ``base`` is a multiple of 4.

Properties
==========

``chardev``
  The socket character device that connects the device to its server.

``base``, ``size``
  The window: its first VME address and its size in bytes.

``am-mask``
  The address modifiers the window answers: bit n set for modifier n.
  The modifiers must name one address width.

``quantum-ns``
  The quantum in nanoseconds, from 1 to 2^60: the device yields to the
  server when this much virtual time has passed since the server's last
  reply.

``slot``
  The device's slot on the VME bus, from 2 to 21.

Example
=======

A server that listens on the UNIX socket ``/tmp/vme.sock`` models a slave
in A24 supervisory data space at 0x800000:

.. code-block:: console

  qemu-system-sparc -machine SS-600MP -icount shift=4,sleep=off \
      -chardev socket,id=vme0,path=/tmp/vme.sock \
      -device vme-remote,bus=vme.0,slot=2,chardev=vme0,base=0x800000,size=0x40000,am-mask=0x2000000000000000,quantum-ns=10000000

A program that starts QEMU can instead pass one end of a connected socket
pair as a file descriptor, ``-chardev socket,id=vme0,fd=3``.

The connection
==============

The connection carries one exchange. It ends when the server ends it,
when the device rejects a reply that breaks the protocol, when the
connection closes, or when QEMU loads a snapshot with ``loadvm`` or
``-loadvm``, which closes the connection. The device then answers its
window from the disconnected image the server handed over when the
exchange began, requests no interrupt, and the guest runs on. It never
opens a second exchange: a listening socket character device that
accepts a new client sends it nothing.

A QEMU that receives an incoming migration opens the exchange when the
migrated virtual machine first starts. It resumes the exchange when the
migrated device was paused by its server, and otherwise closes the
connection.

When QEMU exits normally, through ``quit``, a guest power-off or
``SIGTERM``, the device sends the server a last frame with the virtual
clock, if it can do so without waiting. A server that stops answering
stops QEMU, which then ends only by ``SIGKILL``: the device has no
host-time timeout.
