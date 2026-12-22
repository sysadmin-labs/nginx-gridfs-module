#!/usr/bin/env python3
#
# A MongoDB that is slow to answer a query, for ci/blocking.sh.
#
# usage: ci/slowmongo.py <listen port> <mongod port> <delay seconds> <log>
#
# This sits between nginx and a real mongod and passes every byte through
# unchanged.  A reply to a find or a getMore, the two commands that read
# fs.files and fs.chunks, is held back for the delay before it goes on to
# the client.  Everything else, the handshake, the hello of the driver's
# monitor or a ping, passes at once, so server selection and the
# connection pool see a healthy server and only reading a file is slow.
# That is what a busy or distant MongoDB looks like from the outside.
#
# Every command a client sends writes one line to the log, and each held
# reply one before the delay and one after:
#
#     ask <command> <collection>
#     hold <command> <collection>
#     send <command> <collection>
#
# so a test can wait until a request is actually stuck in the database
# instead of guessing how long that takes, and can count how many round
# trips one download costs.
#
# Only OP_MSG is looked into, which is all libmongoc sends to a server of
# version 3.6 and later.  A message the driver compressed would pass
# unread and undelayed; the URIs in ci/blocking.sh ask for no compression.

import asyncio
import struct
import sys

OP_MSG = 2013
DELAYED = ("find", "getMore")


def command_of(msg):
    """Name and collection of the command in an OP_MSG, or None."""
    if len(msg) < 21:
        return None
    opcode = struct.unpack_from("<i", msg, 12)[0]
    if opcode != OP_MSG:
        return None
    # header 16, flagBits 4, then the first section: kind 0 is the body
    pos = 20
    if msg[pos] != 0:
        return None
    pos += 1
    # BSON document: int32 length, then elements; the first element's
    # name is the command
    pos += 4
    etype = msg[pos]
    pos += 1
    end = msg.index(b"\0", pos)
    name = msg[pos:end].decode("utf-8", "replace")
    pos = end + 1
    coll = ""
    if etype == 0x02:                       # string: find's collection
        slen = struct.unpack_from("<i", msg, pos)[0]
        coll = msg[pos + 4:pos + 4 + slen - 1].decode("utf-8", "replace")
    elif name == "getMore":
        # getMore carries the cursor id first and the collection later
        i = msg.find(b"\x02collection\0", pos)
        if i >= 0:
            p = i + len(b"\x02collection\0")
            slen = struct.unpack_from("<i", msg, p)[0]
            coll = msg[p + 4:p + 4 + slen - 1].decode("utf-8", "replace")
    return name, coll


async def read_message(reader):
    head = await reader.readexactly(16)
    length = struct.unpack_from("<i", head, 0)[0]
    if length < 16 or length > 48 * 1024 * 1024:
        raise ValueError("message length %d" % length)
    return head + await reader.readexactly(length - 16)


class Proxy:
    def __init__(self, upstream, delay, log):
        self.upstream = upstream
        self.delay = delay
        self.log = log

    def note(self, line):
        with open(self.log, "a") as f:
            f.write(line + "\n")

    async def client_to_server(self, reader, writer, held):
        while True:
            msg = await read_message(reader)
            cmd = command_of(msg)
            if cmd is not None:
                self.note("ask %s %s" % cmd)
            if cmd is not None and cmd[0] in DELAYED:
                request_id = struct.unpack_from("<i", msg, 4)[0]
                held[request_id] = cmd
            writer.write(msg)
            await writer.drain()

    async def server_to_client(self, reader, writer, held):
        while True:
            msg = await read_message(reader)
            response_to = struct.unpack_from("<i", msg, 8)[0]
            cmd = held.pop(response_to, None)
            if cmd is not None:
                self.note("hold %s %s" % cmd)
                await asyncio.sleep(self.delay)
                self.note("send %s %s" % cmd)
            writer.write(msg)
            await writer.drain()

    async def handle(self, creader, cwriter):
        try:
            sreader, swriter = await asyncio.open_connection(
                "127.0.0.1", self.upstream)
        except OSError:
            cwriter.close()
            return
        held = {}
        tasks = [
            asyncio.ensure_future(self.client_to_server(creader, swriter,
                                                        held)),
            asyncio.ensure_future(self.server_to_client(sreader, cwriter,
                                                        held)),
        ]
        # Either side closing ends both: a client that hangs up mid-query
        # takes its server connection with it, as it would without us.
        done, _ = await asyncio.wait(tasks,
                                     return_when=asyncio.FIRST_COMPLETED)
        for t in tasks:
            t.cancel()
        for t in done:
            # a side that ended with the connection is the normal way out
            # and not something to print a traceback about
            t.exception()
        for w in (cwriter, swriter):
            try:
                w.close()
            except Exception:
                pass


async def main():
    if len(sys.argv) != 5:
        print("usage: slowmongo.py <listen port> <mongod port> "
              "<delay seconds> <log>", file=sys.stderr)
        sys.exit(2)
    listen, upstream = int(sys.argv[1]), int(sys.argv[2])
    proxy = Proxy(upstream, float(sys.argv[3]), sys.argv[4])
    server = await asyncio.start_server(proxy.handle, "127.0.0.1", listen)
    proxy.note("listening %d" % listen)
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
