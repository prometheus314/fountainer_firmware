# Zertifikate & Schlüssel — Struktur, Nutzung, Neuausstellung

Alle Kryptomaterialien des Testbeds liegen in einer **privaten PKI außerhalb der
Git-Repositories**: im Ordner `../CA` (Geschwisterordner von `fountainer_firmware`
und `fountainer_server`). Grundregeln:

- **Die CA verlässt diesen Rechner nicht** und wird in keinem Git-Repository
  versioniert. In den Repos liegen ausschließlich generierte, git-ignorierte
  Kopien bzw. Embeddings.
- **Keine eFuses / keine unumkehrbaren Mechanismen** auf dem ESP32. Die
  OTA-Signaturprüfung ist eine reine Software-Prüfung ("Signed App Verification
  without Secure Boot") — der Chip bleibt vollständig wiederverwendbar.
- Passwörter der Testbed-Schlüssel: siehe `../CA/PASSWORDS.md` (bewusst **nicht**
  in diesem Repo). Alle Testbed-Zertifikate sind Dummys und werden für den
  Produktiveinsatz ersetzt.

## 1. Übersicht: Wer hat welches Material?

```mermaid
flowchart LR
    subgraph CA["../CA (nur auf diesem Rechner)"]
        ROOT["Root-CA<br/>root/private/ca.key.pem (RSA-4096)<br/>root/certs/ca.crt.pem"]
        SRV["Server-Zertifikat<br/>server/server.key.pem + .crt.pem"]
        ESP["Geräte-Zertifikat<br/>esp32/esp32.key(.plain).pem + .crt.pem"]
        OTA["OTA-Signing-Key<br/>ota_signing/ota_signing_key.pem (RSA-3072)"]
    end
    subgraph FW["fountainer_firmware"]
        CERTS["src/network/certs/<br/>ca.crt + client.crt + client.key<br/>(git-ignoriert, Kopien)"]
        GEN["certs_gen.c (generiert)"]
    end
    subgraph SV["fountainer_server"]
        ENV["run_server.py liest<br/>TLS_CERT/TLS_KEY/TLS_CLIENT_CA<br/>relativ: ../CA/…"]
    end
    ROOT -- signiert --> SRV & ESP
    SRV --> ENV
    ESP -- kopiert --> CERTS --> GEN
    OTA -- signiert Images<br/>(tools/sign_firmware.py) --> FW
```

| Material | Ort | Verwendung |
|---|---|---|
| Root-CA (RSA-4096) | `../CA/root/` | stellt Server- und Gerätezertifikate aus; Vertrauensanker beider Seiten |
| Server-Zertifikat (RSA-3072) | `../CA/server/` | TLS-Serveridentität (wss :8443, Firmware-Download :8080); SAN: `192.168.1.12`, `127.0.0.1`, `server1.lab.melowsyne.com`, `localhost` |
| Gerätezertifikat (RSA-3072) | `../CA/esp32/` | mTLS-Clientidentität des ESP32 (CN = device_id) |
| OTA-Signing-Key (RSA-3072) | `../CA/ota_signing/` | signiert jedes Firmware-Image (Secure-Boot-V2-Signaturblock, Software-Prüfung beim OTA) |

**Warum ein unverschlüsselter Geräte-Key (`esp32.key.plain.pem`)?** Der
esp_websocket_client unterstützt keine Key-Passphrase; ein Schutz im Flash wäre
nur über Flash-Encryption (= eFuse) möglich, was per Projektregel ausgeschlossen
ist. Gleiches gilt für `ota_signing_key.pem` (Build-Automatisierung); davon
existiert eine passwortgeschützte Archivkopie (`.enc.pem`).

## 2. Wie das Material in Firmware und Server gelangt

- **Firmware:** `tools/ensure_network_json.py` (PlatformIO-Pre-Script) liest
  `src/network/certs/{ca.crt.pem, client.crt.pem, client.key.pem}` und erzeugt
  daraus das git-ignorierte `src/network/certs_gen.c`. Fehlende Dateien werden
  zu leeren Strings — die Firmware fällt dann auf unverschlüsseltes `ws://`
  zurück (nur für die allererste Inbetriebnahme gedacht). Die drei Dateien sind
  Kopien aus `../CA` (`ca.crt.pem` ← `root/certs/`, `client.*` ← `esp32/`,
  wobei `client.key.pem` die **plain**-Variante ist).
- **Server:** `run_server.py` erhält die Pfade über Umgebungsvariablen —
  relativ zum Serververzeichnis:
  `TLS_CERT=../CA/server/server.crt.pem TLS_KEY=../CA/server/server.key.pem`
  `TLS_KEY_PASSWORD=<siehe PASSWORDS.md> TLS_CLIENT_CA=../CA/root/certs/ca.crt.pem`
- **OTA-Signatur:** `tools/sign_firmware.py` (Post-Script, relativ
  `../CA/ota_signing/ota_signing_key.pem`) hängt an jedes gebaute Image den
  Signaturblock an. Fehlt der Key, warnt der Build und lässt das Image
  unsigniert (reines Dev-Szenario — das Gerät lehnt es beim OTA ab).

## 3. Anleitungen

Alle Kommandos werden in `../CA` ausgeführt; `<PW>` steht für die Passwörter aus
`PASSWORDS.md`. Die Skript-Referenz für alles Folgende ist `../CA/gen_pki.sh` —
es ist idempotent (erzeugt nur, was fehlt).

### 3.1 Komplette PKI neu aufsetzen

```bash
cd ../CA && ./gen_pki.sh
```
Erzeugt Root-CA, Server-Zertifikat, ESP32-Zertifikat und OTA-Signing-Key mit
den dokumentierten Extensions (CA: `v3_ca`; Server: `serverAuth` + SAN;
Gerät: `clientAuth`). Gültigkeitsfenster bewusst 2020–2040: ein ESP32 ohne
Zeitsynchronisation lehnt Zertifikate ab, die "in der Zukunft" beginnen.

### 3.2 Neues Gerätezertifikat ausstellen (weiteres Gerät)

Der CN **muss** der `device_id` des Geräts entsprechen (z. B.
`esp32-a1b2c3d4e5f6`) — der Server prüft die Identität gegen das
Client-Zertifikat.

```bash
cd ../CA
ID="esp32-NEUEID"                        # = device_id des neuen Geräts
mkdir -p "$ID"
# 1) Schlüssel (verschlüsselt) + unverschlüsselte Kopie fürs Embedding
openssl genrsa -aes256 -passout pass:<GERAETE_PW> -out "$ID/$ID.key.pem" 3072
openssl rsa -in "$ID/$ID.key.pem" -passin pass:<GERAETE_PW> -out "$ID/$ID.key.plain.pem"
chmod 600 "$ID"/*.pem
# 2) CSR mit CN = device_id
openssl req -new -sha256 -key "$ID/$ID.key.pem" -passin pass:<GERAETE_PW> \
    -subj "/O=Melowsyne Unipessoal Lda/CN=$ID" -out "$ID/$ID.csr.pem"
# 3) Von der CA signieren (clientAuth, Gültigkeit wie Bestand)
openssl ca -batch -config openssl.cnf -notext -md sha256 -passin pass:<CA_PW> \
    -startdate 20200101000000Z -enddate 20400101000000Z \
    -extensions v3_client -in "$ID/$ID.csr.pem" -out "$ID/$ID.crt.pem"
```

Danach ins Gerät bringen:

```bash
cd ../fountainer_firmware
cp ../CA/root/certs/ca.crt.pem       src/network/certs/ca.crt.pem
cp ../CA/$ID/$ID.crt.pem             src/network/certs/client.crt.pem
cp ../CA/$ID/$ID.key.plain.pem       src/network/certs/client.key.pem
./build.sh        # Pre-Script bettet die neuen Dateien automatisch ein
```
Erstauslieferung per USB (`./flash.sh`); alle Folge-Updates laufen signiert
per OTA. Serverseitig das Gerät in `devices.json` registrieren (device_id +
HMAC-Key).

### 3.3 Server-Zertifikat erneuern / andere Adresse

Bei neuem Hostnamen oder neuer IP zuerst die SAN-Liste in
`../CA/openssl.cnf` (`[ server_alt ]`) anpassen, dann:

```bash
cd ../CA
rm server/server.crt.pem server/server.csr.pem     # Key kann bleiben
./gen_pki.sh                                        # stellt nur das Fehlende neu aus
```
Server neu starten — die Geräte prüfen gegen die (unveränderte) Root-CA und
akzeptieren das neue Zertifikat ohne Firmware-Änderung, solange die
kontaktierte Adresse in der SAN-Liste steht.

### 3.4 OTA-Signing-Key tauschen (Vorsicht: Reihenfolge!)

Der **öffentliche** Teil des Signing-Keys ist in der Firmware eingebettet —
ein laufendes Gerät akzeptiert nur Images mit dem Key, den seine AKTUELLE
Firmware kennt. Deshalb zweistufig:

1. Übergangs-Firmware bauen, die **beide** Public Keys akzeptiert (alt + neu),
   und mit dem **alten** Key signiert per OTA ausrollen.
2. Erst danach auf den neuen Key umstellen und den alten zurückziehen.

Ein direkter Tausch würde alle Feldgeräte von weiteren OTAs aussperren
(dann hilft nur noch USB).

### 3.5 Root-CA tauschen

Wie 3.4, nur eine Ebene höher: Übergangs-Firmware mit altem **und** neuem
CA-Zertifikat im Truststore ausrollen, Server auf das neue Zertifikat
umstellen, dann die alte CA aus der Firmware entfernen. Für das Testbed ist
der einfachere Weg oft: Gerät ist erreichbar → neue `certs/`-Kopien → OTA.

## 4. Checkliste vor jedem Commit

- `git status` darf **nie** zeigen: `*.pem`, `src/network/certs/`,
  `certs_gen.c`, `network.json`, `network_json_gen.c` (alle git-ignoriert —
  Ignorierliste nicht aufweichen).
- Neue Schlüssel/Passwörter ausschließlich in `../CA/PASSWORDS.md`
  dokumentieren, nie in Repo-Dateien.
