# tools/

## `ota.py`: update a wearable over BLE from a computer

It uploads a signed image and reboots the device into it as a **test**. It **confirms** the image only after the device comes back and reports the same SHA-256 as the file. If anything goes wrong, the image stays unconfirmed and MCUboot reverts it.

### Before you run it

- The device must run firmware with MCUmgr over BLE (OTA Phase 2). Phase 1 firmware doesn't have it yet.
- The device must be docked and advertising.
- Give your terminal app Bluetooth access: System Settings → Privacy & Security → Bluetooth. Without it, macOS kills the script with exit code 134 and no message.
- Install `uv` (`brew install uv`). Without uv, run `pip install "smpclient[ble]~=7.4"` and use `python3` instead of `uv run`.

### Run

```sh
uv run tools/ota.py ~/build-wearable/app/zephyr/zephyr.signed.bin
uv run tools/ota.py <image> --device Cicada-3F2A   # name or address, when several are nearby
```

Always pass `zephyr.signed.bin`. The script rejects `.hex` files and unsigned images. If it gets interrupted, run the same command again: it skips the upload if the new image is already running and just confirms it.

### What the output means

| Last line | Meaning | Do |
|---|---|---|
| `done: <version> is running and confirmed` | Updated | Nothing |
| `... is running and confirmed. Nothing to do.` | It already runs this image | Nothing |
| `device came back on a different image` | MCUboot rejected the image (wrong key?) or reverted it | Check the build and signing key |
| `device didn't come back within ...` | The new image probably can't do BLE | Wait. It reverts at the next reset (the OTA Phase 3 probation timer forces one), then retry |
| `device refused to reset (docked?)` | The device blocked the update | Dock it and re-run |

### Other commands

```sh
uvx smpmgr --ble "Cicada Wearable" image state-read          # what's running, hashes, confirmed?
uvx smpmgr --ble "Cicada Wearable" upgrade <image>           # upload + test boot, NO confirm (for testing revert)
```

Never use `smpmgr ... --confirm` on a potted device. It skips the test boot.
