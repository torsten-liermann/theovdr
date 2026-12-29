# Anbieterdaten & Versionsliste (`daten/`)

Dieser Ordner enthält die signierten Anbieter-Startfrequenzen (DVB-C und DVB-S/S2), Senderreihenfolgen, Logo-Lizenzliste und die Versionsliste für **TheoVDR** (VDR für die ReelBox Avantgarde II).

- `anbieter.json` – Länder- und Anbieterliste mit belegten Quellen (`dtv-scan-tables` / öffentliche Frequenzraster)
- `reihenfolgen.json` – Standard-Senderreihenfolgen für TV und Radio
- `logos/index.json` – ausschließlich lizenzrechtlich geklärte Logos (keine fremden Markenlogos)
- `versionen.json` – veröffentlichte Versionen mit SHA-256, Dateigröße und Ausschluss von `karte.bin`
- `manifest.json` – SHA-256-Übersicht und anti-rollback `generation` (offline mit Ed25519 signiert als `manifest.json.sig`)

Prüfung:

```bash
python3 -B daten/tools/pruefe_daten.py --root daten
```
