# OTA updates for the Cicada wearable

The retainer gets potted, so after that its firmware can only change over BLE. This covers the one-time setup and how to push an update from a Mac with `tools/ota.py`.

## How it works

- **MCUboot** sits at the start of flash. At every boot it checks the app's signature, and it swaps in a new image when one is marked for testing.
- **MCUmgr (SMP over BLE)** runs inside the app. It receives the new image into slot 1.
- **`tools/ota.py`** runs on the computer. It uploads the image, marks it for a test boot and resets the device. Once the device is back on the new image and reports the same SHA-256 as the file, it confirms the image.

A test image that never gets confirmed is reverted by MCUboot at the next reset. A broken update therefore falls back to the old firmware instead of bricking the device.

| Region | Address | Size |
|---|---|---|
| MCUboot | `0x00000` | 48 KB |
| Slot 0 (running app) | `0x0C000` | 220 KB |
| Slot 1 (upload target) | `0x43000` | 220 KB |
| Storage (FCB, sensor data) | `0x7A000` | 24 KB |

An update doesn't touch storage, so recorded data survives.

## Signing key

We use **MCUboot's default RSA-2048 key**. MCUboot ships it in its repo, so no key setting appears in `app/sysbuild.conf`:

```
~/zephyrproject/bootloader/mcuboot/root-rsa-2048.pem
```

The build signs `zephyr.signed.bin` with the private half. MCUboot has the public half compiled in, and it refuses any image that wasn't signed with the matching key:

```
-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA0QYIGhhELBjo+/33DaNP
H7vuXvmq0ksY01rpbRiAGfnwnDQby/O8dNtC54x/EFN+Q14NVyxE0WcIDw27XO7s
s5nf4E2EC6p3QWDtFShJpwG0PBDmaYwvX6xBTZ5cFN/y+M89Hm/nW7q0qciIfkc8
lMN3Z1RLqo04NcpiYX634RXbd3PUvntyIYlpJPv4ZW5kPsgO14XVXErkUw0v/7f9
8xM5gz+jrtIPp2qd+f64zvoqvq+44PqCN1T0PuEr0NMIWBj2XkzIiIExrV+wghfy
imknI/Orhz6TGh3+6PgaJGZZ+Byr3M5oG2ZkNez6DRGdr1w6p9FnxkfvsUssYuHR
yQIDAQAB
-----END PUBLIC KEY-----
```

Its SHA-256 (DER) is `a14bcb1bf9bb821146ba32838217e476f5412621320534ffe490a1890c994660`.

What that means:

- Every build prints `WARNING: Using default MCUboot signing key file`. That's expected.
- **Anyone can sign an image this device will accept**, because MCUboot publishes the private key along with the public one. The BLE update service doesn't require pairing either. This is fine on the bench, not for a device someone wears.
- **The key is baked into MCUboot, and MCUboot can only be replaced over SWD.** A potted unit keeps whatever key it was potted with. To switch to a private key:
  1. Generate one from `~/zephyrproject`: `python3 bootloader/mcuboot/scripts/imgtool.py keygen -k ~/cicada-keys/cicada.pem -t rsa-2048`. Keep it outside the repo and back it up: losing it means no more updates.
  2. Set `SB_CONFIG_BOOT_SIGNATURE_KEY_FILE` in `app/sysbuild.conf` to its absolute path.
  3. Rebuild and flash over SWD before potting.

To check that an image is signed with this key:

```sh
cd ~/zephyrproject
python3 bootloader/mcuboot/scripts/imgtool.py verify \
    -k bootloader/mcuboot/root-rsa-2048.pem ~/build-wearable/app/zephyr/zephyr.signed.bin
```

## One-time setup

### Each board: MCUboot plus the first app, over SWD

```sh
cd ~/zephyrproject
west build -p --sysbuild -b nrf52dk/nrf52832 -d ~/build-wearable <this repo>/app
west flash -d ~/build-wearable --runner jlink
```

- **Always build with `--sysbuild`.** Without it the app is linked at `0x0`, and flashing it erases MCUboot.
- **Always pass `--runner jlink`.** Otherwise west tries `nrfutil`. Sysbuild also ignores `-DBOARD_FLASH_RUNNER`.
- If JLinkExe says `Cannot connect to the probe`, another tool is holding the J-Link, usually `west attach`, `west rtt` or a VS Code debug session. Close it first.
- **ST-Link instead of a J-Link:** use OpenOCD directly. `west flash` doesn't work with it.
  ```sh
  openocd -f interface/stlink.cfg -f target/nrf52.cfg \
    -c "program $HOME/build-wearable/mcuboot/zephyr/zephyr.hex verify" \
    -c "program $HOME/build-wearable/app/zephyr/zephyr.signed.hex verify reset exit"
  ```

### The computer

- Install `uv` with `brew install uv`. The script declares its own dependency (`smpclient[ble]`), so `uv run` installs it. Without uv: `pip install "smpclient[ble]~=7.4"`, then use `python3` instead of `uv run`.
- Give your terminal app Bluetooth access: System Settings → Privacy & Security → Bluetooth. Without it, macOS kills the script with exit code 134 and no message.
- Close the iOS app. The wearable accepts only one connection, and the app may grab it first.

## Push an update

1. **Build it, but don't flash it.** Run `west build -d ~/build-wearable`. The file to send is `~/build-wearable/app/zephyr/zephyr.signed.bin`.
2. **Get the wearable advertising.** Until OTA Phase 3 it only advertises in PAIRING: docked, after a COLLECT session, with data in flash.
   1. Undock it.
   2. Wait for `Entering COLLECT` in RTT and let a sample or two land (one every 30 s).
   3. Dock it.

   COLLECT needs real sensor contact, because `BYPASS_AFE_CONTACT` is 0 in `app/src/afe/afe.c`. On the bench without a sensor, set it to 1. Otherwise the wearable goes PREP → CHARGING and never advertises.
3. **Run the script from the repo root:**
   ```sh
   uv run tools/ota.py ~/build-wearable/app/zephyr/zephyr.signed.bin --reboot-timeout 10
   ```
   It uploads with a % counter, then resets the device. After the reset the wearable boots into CHARGING, which doesn't advertise, so the script's `device didn't come back` is expected for now.
4. **Confirm it.** Undock, wait for COLLECT, dock, and run the same command again. It sees that the new image is running, skips the upload and confirms it.

Until step 4 the new image is unconfirmed: any reset (watchdog, crash, power loss) puts the old one back. Once Phase 3 makes the wearable advertise whenever it's docked, steps 3 and 4 become a single run without `--reboot-timeout`.

Options:

| Option | Default | Use |
|---|---|---|
| `--device` | `Cicada Wearable` | BLE name or address, when several wearables are nearby |
| `--reboot-timeout` | `120` s | How long to wait for the device after the reset |

The script only accepts `zephyr.signed.bin`. It rejects `.hex` files and unsigned images. It's safe to re-run: if the image is already running, it skips the upload.

## What the output means

| Last line | Meaning | Do |
|---|---|---|
| `done: <version> is running and confirmed` | Updated | Nothing |
| `... is running and confirmed. Nothing to do.` | It already runs this image | Nothing |
| `device didn't come back within ...` | Expected until Phase 3 (see above). Otherwise the new image can't do BLE | Do step 4. If it never comes back, it reverts at the next reset |
| `device came back on a different image` | MCUboot rejected the image (wrong key?) or reverted it | Check the build and the signing key |
| `device refused to reset` | The device blocked the reset | Check RTT, then re-run |
| `Error reading MCUMgr parameters ... ENOTSUP` | Harmless. The firmware doesn't answer smpclient's buffer-size query, so it sends one BLE packet per chunk | Nothing |

The version shows as `0.0.0` because the app has no `app/VERSION` file. The script compares hashes, not versions, so this doesn't matter.

## Other commands

```sh
uvx smpmgr --ble "Cicada Wearable" image state-read   # what's in each slot, hashes, confirmed?
uvx smpmgr --ble "Cicada Wearable" upgrade <image>    # upload + test boot, no confirm (to test a revert)
```

Never use `smpmgr upgrade --confirm` on a potted device. It confirms the image without the test boot, so a broken image would stick.

## Files

| File | What it does |
|---|---|
| `app/sysbuild.conf` | Turns on MCUboot (`SB_CONFIG_BOOTLOADER_MCUBOOT=y`) |
| `app/sysbuild/mcuboot.overlay` | MCUboot's devicetree: boot partition, LDO regulator (this board has no DC/DC inductor) |
| `app/sysbuild/mcuboot.conf` | Keeps MCUboot off UART0, which is the case link |
| `app/prj.conf`, OTA block | MCUmgr image and OS groups, BLE transport, 247-byte MTU |
| `tools/ota.py` | The update script |
