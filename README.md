# gb4-audio

Out-of-tree DKMS driver and ALC298 fixup patch for the internal quad-speaker setup in the **Samsung Galaxy Book4 Pro 14" (`940XGK`)**.

> **Note:** This driver was developed with AI assistance. Amplifier register and DSM initialization tables are taken from the CA07 project tables of the Windows `ADIAmpDriver.sys`.

## Hardware

- **Machine:** Samsung Galaxy Book4 Pro 14" (`NP940XGK` / DMI `940XGK`)
- **Codec:** Realtek ALC298 (`144d:ca07`)
- **Amplifiers:** 4× Maxim MAX98390 smart amplifiers on CPU I2C (2 woofers + 2 tweeters)

## Hardware Safety Notice

- The tweeters are rated at **max 2 W**.
- On-chip DSM protection is enabled using the CA07 `TPROT` startup values.
- `DSM_VOL` is capped at the Windows defaults per role: woofer `0x98`, tweeter `0x8d`.
- Do not bypass DSM initialization or raise tweeter volume limits without verified hardware measurements.

## Architecture

| Component | Description |
| --- | --- |
| `gb4-max98390/gb4-max98390-smi.c` | Out-of-tree stand-in for `serial-multi-instantiate`. Binds to the single ACPI client `i2c-MAX98390:00` and replaces it with four clients (`i2c-MAX98390:00-max98390-hda.0`..`3`). Restores the original client on unload. |
| `gb4-max98390/gb4-max98390.c` | HDA side-codec component driver. Initializes all four amps when bound to `144d:ca07`, keeps them disabled at idle (`GLOBAL_EN=0`, `SPK_EN=0`), enables/disables them via the HDA playback hook, exposes `amp_enable` in sysfs, and supports `s2idle` suspend/resume. |
| `gb4-max98390/gb4-max98390-tables.h` | CA07 register and DSM tables for the woofer and tweeter roles. |
| `gb4.patch` | Adds `ALC298_FIXUP_SAMSUNG_MAX98390_4_AMPS` for PCI quirk `144d:ca07` to `snd-hda-codec-alc269`, binding the four components and routing NID `0x06` to I2S slot 1 for the right channel. |
| `prepare.py` | DKMS `PRE_BUILD` script. Uses bundled Ubuntu HDA sources when module `srcversion` matches; otherwise downloads the exact matching, APT-authenticated `linux-source` package, verifies its SHA256, extracts only the required `.c`/`.h` files, and applies `gb4.patch` strictly without fuzz. |
| `systemd/gb4-audio-retry.{service,timer}` | Optional systemd timer/service that retries the DKMS build after boot if an offline kernel upgrade prevented downloading matching Ubuntu sources. |

## Prerequisites

- Ubuntu generic kernel (`x86_64`)
- `linux-headers-$(uname -r)`
- `dkms`
- `build-essential`
- `python3-apt`

```bash
sudo apt install dkms build-essential python3-apt "linux-headers-$(uname -r)"
```

## Installation

1. Copy the source tree into `/usr/src/gb4-audio-0.3`:

   ```bash
   sudo cp -r . /usr/src/gb4-audio-0.3
   ```

2. Build and install via DKMS:

   ```bash
   sudo dkms add gb4-audio/0.3
   sudo dkms install gb4-audio/0.3
   ```

3. If `snd-hda-codec-alc269` is included in your initramfs, regenerate it:

   ```bash
   if lsinitrd -k "$(uname -r)" | grep -q "snd-hda-codec-alc269.ko"; then
     sudo update-initramfs -u -k "$(uname -r)"
   fi
   ```

4. *(Optional)* Install the offline-upgrade retry units:

   ```bash
   sudo cp systemd/gb4-audio-retry.service systemd/gb4-audio-retry.timer /etc/systemd/system/
   sudo systemctl daemon-reload
   sudo systemctl enable gb4-audio-retry.timer
   ```

5. Reboot to load the patched `snd-hda-codec-alc269` and the MAX98390 modules.

## Verification

Check DKMS status and kernel logs after reboot:

```bash
dkms status gb4-audio/0.3
sudo dmesg | grep -iE 'gb4-max98390|max98390-hda|alc298|144d:ca07'
```

Verify that the playback hook toggles all four amps (`0000` -> `1111` -> `0000`):

```bash
D=/sys/bus/i2c/devices/i2c-MAX98390:00-max98390-hda
st() { echo "$1: $(cat $D.0/amp_enable)$(cat $D.1/amp_enable)$(cat $D.2/amp_enable)$(cat $D.3/amp_enable)"; }
st idle
speaker-test -t sine -f 440 -c 2 -l 1 &
sleep 1
st playing
wait
sleep 10
st after
```

## Uninstall / Rollback

```bash
sudo dkms remove gb4-audio/0.3 --all
sudo rm -rf /usr/src/gb4-audio-0.3
sudo depmod -a
# If installed:
sudo systemctl disable --now gb4-audio-retry.timer
sudo rm -f /etc/systemd/system/gb4-audio-retry.service /etc/systemd/system/gb4-audio-retry.timer
sudo systemctl daemon-reload
```

Reboot to restore the distribution `snd-hda-codec-alc269` module.

## Limitations

- `prepare.py` intentionally checks for DMI `product_name == "940XGK"` and Ubuntu generic kernels (`linux` or `linux-hwe-*`).
- If a kernel update changes the HDA sources such that `gb4.patch` does not apply cleanly without fuzz, DKMS skips the build and preserves the stock Ubuntu driver.
- `44.1 kHz` native playback is not separately handled in the driver; on desktop Ubuntu, PipeWire resamples audio to `48 kHz`.

## License

GPL-2.0-only (see [LICENSE](LICENSE)).
