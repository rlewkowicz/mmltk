# iPhone camera in Live

Use Safari on an iPhone and an NVIDIA GPU with H.264 decoding on the desktop.
Connect both to the same trusted LAN. Allow TCP and UDP port 8443 only on
that network. The phone sends video. Inference stays on the desktop.

## First connection

1. Choose the GPU in **Live** and select **Phone**. If already selected,
   click **Start Live**. Leave the desktop at **Waiting for camera**.
2. Choose **First time? Get certificate**. Scan the QR with the iPhone
   camera and open it in Safari. Allow the download. If saved to Files,
   open `MMLTK-Phone.cer`.
3. Open **Settings → Profile Downloaded**. The download uses HTTP.
   **Compare the full SHA-256 fingerprint with Live. Discard a mismatch.**
   [Install the matching profile](https://support.apple.com/en-us/102400).
4. Under **Settings → General → About → Certificate Trust Settings**,
   enable [full trust](https://support.apple.com/en-us/102390) for the
   matching **MMLTK Phone** root. Choose **Show camera QR** on the desktop.

A trusted root can sign certificates for other sites. Protect `authority.pem`
under `$XDG_DATA_HOME/mmltk/phone` or its default `~/.local/share/mmltk/phone`.
Only the public certificate is downloadable. Remove the profile under
**Settings → General → VPN & Device Management** when you retire this camera.

## Connect

Scan the camera QR or open the displayed HTTPS address ending in `/phone`
and enter the eight-digit code. Keep both private. Live accepts one sender.

Choose the front or rear camera and quality. Tap **Start camera**, grant
access and keep Safari visible with the phone unlocked. Use **Edit crops**
on the desktop to see the whole source. Applying a layout sends the
bounding rectangle of the crops. The local preview remains full size.
[Assign models and classes](gui-interaction.md#models-and-crops) on the desktop.

**Stop camera** releases the camera and disables retries. **Stop Live**
closes the desktop listener and invalidates the code.

## Reconnect

Leave the paired tab open. It retries after interruptions. Locking the
phone or hiding Safari releases the camera. Return to the tab and tap
**Start camera** if needed. After desktop relaunch, select **Start Live**.
For an IP change, restart Live and scan the refreshed QR. Pair again if
you close the tab, clear session data or pair another sender.

## Quality and bandwidth

Auto first tries 720p at 60 fps. Try 720p at 30 fps under network pressure.
Compare the phone's **Camera** and **Sent** rates with desktop **Delivered
frames**. Check **Incoming video** for oriented dimensions after cropping.
**Receive → GPU** measures local decode and conversion from media arrival.
Measure network and camera latency separately.

## Connection checks

| Symptom | Check |
| --- | --- |
| Page unreachable | Waiting state, desktop LAN address, TCP 8443 and guest Wi-Fi isolation |
| Certificate warning | Verify the IP, profile fingerprint and trust before granting access |
| Pairing rejected | Stop any other sender. After five failed codes, wait one minute. |
| Page works but video stalls | UDP 8443 and the requested camera mode |

## Implementation and verification

The [pairing service](../src/backend/media/phone/src/https.rs) serves the
certificate and negotiates WebRTC. The [Safari page](../src/backend/media/phone/src/phone.html)
selects the camera or cropped video. The [receiver](../src/backend/media/phone/src/lib.rs)
feeds the [GPU decoder](../src/backend/media/live/ingress/phone_capture.cpp),
which preserves H.264 dependencies even if Live skips intermediate frames.

```bash
./mmltk --test browser-app -- --rust-package mmltk-phone
./mmltk --test browser-app -- --js-test-name-pattern phone
./mmltk --test browser-app -- --rust-package mmltk-browser-app phone
./mmltk --test application-systems --executable mmltk_backend_media_live_tests -- "[phone]"
```

On a device, compare 720p60 and 1080p60 with inference off, then on.
Rotate the phone, apply an off-center crop, lock and resume, then relaunch
the desktop. Confirm the previous code fails in a new tab after Stop.
