#!/usr/bin/env python3
"""Logs into a real neoLegacy server once, prints what arrives for ~10 s, then quits.
    python test_login.py                      (server on 127.0.0.1:25565, version auto-detected)
    python test_login.py 192.168.1.5:25565 --net-version 560
"""
import argparse, asyncio, logging
import lce_upstream, upstream as up

async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("server", nargs="?", default="127.0.0.1:25565")
    ap.add_argument("--net-version", type=int)
    a = ap.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(message)s")
    host, _, port = a.server.rpartition(":")
    ver = a.net_version
    if ver is None:
        print("Listening 4 s for the server's LAN broadcast (needs lan-advertise=true)...")
        ver = await lce_upstream.detect_net_version()
        if ver is None:
            print("Could not detect the version. Re-run with --net-version N"); return
    print("server netcode version:", ver)
    u = lce_upstream.LCEUpstream(host, int(port), ver)
    try:
        await u.connect("VitaTest")
    except Exception as e:
        print("LOGIN FAILED:", e); return
    counts = {}
    end = asyncio.get_event_loop().time() + 10
    while asyncio.get_event_loop().time() < end:
        try:
            ev = await asyncio.wait_for(u.events.get(), 1)
        except asyncio.TimeoutError:
            continue
        counts[type(ev).__name__] = counts.get(type(ev).__name__, 0) + 1
        if isinstance(ev, up.JoinOk): print("JOINED at", ev.x, ev.y, ev.z)
        if isinstance(ev, up.Chat): print("chat:", ev.text)
        if isinstance(ev, up.Disconnect): print("DISCONNECTED:", ev.reason); break
    print("events received:", counts)
    print("packets parsed:", u.stats["packets"], "bytes:", u.stats["bytes"])
    await u.close()
asyncio.run(main())
