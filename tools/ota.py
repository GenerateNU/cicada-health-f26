#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = ["smpclient[ble]~=7.4"]
# ///
"""Update a Cicada wearable over BLE: upload, test-boot, check the hash, confirm.

The image is only confirmed after the device has rebooted into it and reports
its hash over BLE. Anything else leaves it unconfirmed, so MCUboot reverts it.
Safe to re-run: an image that is already running but unconfirmed is just confirmed.
"""
import argparse
import asyncio
import sys
import time

from smpclient import SMPClient
from smpclient.generics import error
from smpclient.mcuboot import IMAGE_TLV, ImageInfo
from smpclient.requests.image_management import ImageStatesRead, ImageStatesWrite
from smpclient.requests.os_management import ResetWrite
from smpclient.transport.ble import SMPBLETransport


def die(msg: str) -> None:
    sys.exit(f"ota: {msg}")


async def connect(device: str, timeout_s: float) -> SMPClient:
    client = SMPClient(SMPBLETransport(), device, timeout_s=10)
    await client.connect(connect_timeout_s=timeout_s)
    return client


async def reconnect(device: str, timeout_s: float) -> SMPClient:
    # ponytail: fixed wait so we don't reach the old image in the ~250 ms before it resets.
    await asyncio.sleep(5)
    deadline = time.monotonic() + timeout_s
    while True:
        try:
            return await connect(device, 10)
        except Exception as e:
            if time.monotonic() > deadline:
                die(f"device didn't come back within {timeout_s:.0f} s ({e}). "
                    "Not confirmed: if the new image is broken, it reverts by itself.")
            await asyncio.sleep(2)


async def running_image(client: SMPClient):
    r = await client.request(ImageStatesRead())
    if error(r):
        die(f"reading image states failed: {r}")
    return next((i for i in r.images if i.slot == 0), None)


async def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("image", help="signed image, e.g. ~/build-wearable/app/zephyr/zephyr.signed.bin")
    p.add_argument("--device", default="Cicada Wearable",
                   help="BLE name or address (default: %(default)s)")
    p.add_argument("--reboot-timeout", type=float, default=120,
                   help="seconds to wait for the device after reset (default: %(default)s)")
    a = p.parse_args()

    if not a.image.endswith(".bin"):
        die("pass the signed .bin (zephyr.signed.bin), not the .hex or the unsigned zephyr.bin")
    try:
        info = ImageInfo.load_file(a.image)
        new_hash = info.get_tlv(IMAGE_TLV.SHA256).value
    except Exception as e:
        die(f"{a.image} is not an MCUboot-signed image ({e})")
    data = open(a.image, "rb").read()
    print(f"image {info.header.ver}, sha256 {new_hash.hex()[:16]}, {len(data)} bytes")

    print(f"connecting to {a.device!r}...")
    client = await connect(a.device, 30)
    running = await running_image(client)

    if running is None or bytes(running.hash) != new_hash:
        print("uploading to slot 1...")
        async for offset in client.upload(data):
            print(f"\r  {offset * 100 // len(data):3d} %", end="", flush=True)
        print()
        if error(r := await client.request(ImageStatesWrite(hash=new_hash))):
            die(f"marking the image for a test boot failed: {r}")
        if error(r := await client.request(ResetWrite())):
            die(f"device refused to reset (docked?): {r}. The image stays in slot 1, not booted.")
        try:
            await client.disconnect()
        except Exception:
            pass  # the link drops as the device resets

        print("rebooting into the new image (MCUboot swaps the slots)...")
        client = await reconnect(a.device, a.reboot_timeout)
        running = await running_image(client)
        if running is None or bytes(running.hash) != new_hash:
            die("device came back on a different image (MCUboot rejected or reverted it). "
                "Not confirming.")

    if running.confirmed:
        print(f"{running.version} is running and confirmed. Nothing to do.")
        return

    if error(r := await client.request(ImageStatesWrite(confirm=True))):
        die(f"confirm failed: {r}. Still unconfirmed, so it will revert.")
    running = await running_image(client)
    if not running.confirmed:
        die("device didn't keep the confirm. It will revert on the next reset.")
    print(f"done: {running.version} is running and confirmed")
    await client.disconnect()


if __name__ == "__main__":
    asyncio.run(main())
