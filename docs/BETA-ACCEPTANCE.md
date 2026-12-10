# Private Caption beta acceptance
Target: macOS 26, Apple silicon. No installable Mac build or Apple Speech result is claimed from Linux.
Private packaging does not contact signing/notarization services or publish.

## Installed-app test — first, without Dante
1. On a clean Mac with no Homebrew/Qt/PortAudio development install, unpack and move the app to Applications.
2. Verify exact candidate hash and source patch; retain the previous app/settings.
3. Launch through Finder. Check launch/quarantine behavior and microphone permission allow/deny/retry.
4. Select built-in microphone or a local USB input. Check meters, explicit engine status, first partial/final, and one-channel pauses.
5. Prepare the locale/model with internet available. Quit/reopen and confirm settings persist.
6. Remove internet connectivity without taking down the LAN. Verify local transcription and a separate LAN reader still work.
7. Check the API/Hub transcript on a test profile; restart Caption and ensure a new utterance cannot replace an old session's line.
8. Revert by quitting the candidate, preserving its settings, and restoring the previous app/settings copy.
Pass only after bundled PortAudio loads without developer paths. An API fixture is not an installed-app or microphone test.

## Later Dante rehearsal — separately authorized
Do not assume access. First record DVS version, license TYPE, and displayed next required refresh/validation (or explicitly unknown). Never record the license key.
Confirm any required online refresh before the rehearsal with Justin. Keep the LAN and Dante clock/routing up while removing internet egress only.
Use approved rehearsal channels with a rollback route; check selected channel, zero frames versus silence, bleed and finalization.
Do not stop DVS, alter production routing, or disconnect the LAN under the label “offline.”
No Dante test or license inspection was performed during private cloud work.

Distribution remains blocked on license selection, explicit signing authorization, clean Mac acceptance, actual speech review, and separate publication approval.
