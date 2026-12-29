# Release- und Signaturablauf für Betreiber

Dieses Dokument beschreibt den reproduzierbaren Ablauf zur Veröffentlichung signierter Anbieterdaten (`daten/`) und Software-Releases über GitHub.

## Grundregeln

1. **Privater Ed25519-Schlüssel niemals im Repository und niemals auf der Box:** Der private Schlüssel liegt ausschließlich offline auf dem Verwaltungsrechner (`chmod 0600`). In `src/rootfs/etc/vdr-daten/pubkey.ed25519` liegt ausschließlich der 32-Byte-**öffentliche** Schlüssel (Base64).
2. **Keine `karte.bin` in Releases:** Öffentliche Releases liefern ausschließlich `theovdr-<VER>-public.zst` und `theovdr-<VER>-usb.img` ohne proprietäre Firmware.
3. **GPL-Quelltexte im selben Release:** Jedes GitHub-Release enthält zusätzlich `theovdr-<VER>-quellen.tar.xz` samt `SHA256SUMS`.
4. **Anti-Downgrade & A/B-Rückfall:** Die Box installiert niemals automatisch eine ältere Version und bestätigt neue Stände erst nach 15 Minuten fehlerfreiem Probebetrieb und sauberem Neustart.

## Ablauf für ein neues Release (`vX.Y.Z`)

1. **Version erhöhen** in genau einer Datei: `produkt.json` (`"version": "X.Y.Z"`).
2. **Bauen & prüfen:**
   ```bash
   ./build.sh check
   ```
3. **Öffentliches Abbild offline mit Ed25519 signieren:**
   ```bash
   python3 -B daten/tools/signiere_daten.py sign \
     --priv "$PRIV_KEY" \
     --file "out/theovdr-X.Y.Z-public.zst" \
     --out  "out/theovdr-X.Y.Z-public.zst.sig"
   ```
4. **GitHub-Release `vX.Y.Z` anlegen** und folgende Dateien anhängen:
   - `theovdr-X.Y.Z-public.zst`
   - `theovdr-X.Y.Z-public.zst.sig`
   - `theovdr-X.Y.Z-usb.img`
   - `theovdr-X.Y.Z-quellen.tar.xz`
   - `SHA256SUMS`
5. **`daten/versionen.json` ergänzen**, Manifest mit erhöhter Generation neu erzeugen, offline signieren und prüfen:
   ```bash
   python3 -B daten/tools/signiere_daten.py rebuild-manifest --root daten --bump-generation
   python3 -B daten/tools/signiere_daten.py sign --root daten --priv "$PRIV_KEY"
   python3 -B daten/tools/pruefe_daten.py --root daten --sig daten/manifest.json.sig --pubkey src/rootfs/etc/vdr-daten/pubkey.ed25519
   python3 -B tools/pruefe_repo.py --repo .
   ```
6. **Erst bei 0 Prüffunden** die Änderungen in `daten/` veröffentlichen.
