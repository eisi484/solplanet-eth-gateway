# Solplanet ASW2000S-S Ethernet-zu-MQTT Gateway (WT32-ETH01)

Standalone-Gateway auf Basis von **ESP-IDF 5.x (C / FreeRTOS / PlatformIO)** für das **WT32-ETH01** Board (ESP32 + LAN8720A Ethernet). Es liest einen Solplanet/AISWEI-Wechselrichter (z. B. **ASW2000S-S**) ausschließlich **lesend** über RS485 (Modbus RTU) aus und stellt die Messwerte per kabelgebundenem Ethernet über MQTT (eingebetteter Broker oder externer Client) für **Node-RED**, **ioBroker**, **InfluxDB** und **Grafana** bereit.

---

## 1. Zweck & Sicherheitsprinzipien

- **Kabel statt WLAN:** Ersetzt einen per WLAN angebundenen Sonoff POWR316 (Tasmota/MQTT) an Standorten mit instabilem Funknetz.
- **Strikt nur lesend:** Es werden ausschließlich die lesenden Modbus-Funktionscodes `0x04` (Read Input Registers) und im Diagnosemodus optional `0x03` (Read Holding Registers) verwendet. Schreibfunktionen (`0x06`, `0x10`) existieren nicht.
- **Wartungsfreier Dauerbetrieb:** Task-Watchdog (15 s), Netzwerk-Selbstheilung (Neustart bei >10 Min. ohne IP), Dual-OTA mit automatischem Rollback bei Fehlstart.
- **Nachtverhalten:** Wenn der Wechselrichter nachts schläft und nicht antwortet, wird `<basis>/availability` auf `offline` gesetzt. Es werden keine Nullwerte erfunden, letzte Tageswerte bleiben *retained* erhalten, und es erfolgt **kein** Neustart des Gateways.

---

## 2. Hardware & Pinbelegung (WT32-ETH01)

| Funktion | GPIO / Pin | Hinweis |
| :--- | :--- | :--- |
| **Ethernet PHY Power** | GPIO16 | HIGH vor PHY-Init, danach 10 ms warten |
| **Ethernet RMII Takt** | GPIO0 | Externer Takt (`EMAC_CLK_EXT_IN`) |
| **Ethernet MDC / MDIO** | GPIO23 / GPIO18 | LAN8720A, PHY-Adresse `1`, kein Reset-Pin |
| **RS485 RX (Standard)** | GPIO4 | Per Software mit TX tauschbar (`uart_swap_pins`) |
| **RS485 TX (Standard)** | GPIO33 | Am Board mit `485_EN` beschriftet, normale GPIO-Funktion |
| **Recovery-Pin** | GPIO32 (`CFG`) | Interner Pull-up; beim Booten auf GND = temporär DHCP + Admin-Passwort nur im RAM zurücksetzen |
| **Nicht verwenden** | GPIO0, 1, 2, 3, 5, 6–11, 12, 13, 15, 17, 19, 21, 22, 25, 26, 27 | Boot/Strapping, UART0 (Flash/Log), LEDs, Flash, Ethernet |

> **Hinweis zu RS485 A/B:** Die differentiellen RS485-Leitungen **A und B** sind **nicht** per Software tauschbar. Falls der Wechselrichter nicht antwortet, müssen ggf. A und B am Kabel getauscht werden.

---

## 3. Verdrahtungsplan

| WT32-ETH01 | TTL-zu-RS485-Modul (Auto-Direction, ohne DE/RE) | RJ45-Stecker am Solplanet ASW2000S-S |
| :--- | :--- | :--- |
| `3V3` | `VCC` | — |
| `GND` | `GND` | Pin 4 (und optional Pin 5) = `GND` |
| `GPIO4` (ESP-RX) | `TXD` | — |
| `GPIO33` (ESP-TX) | `RXD` | — |
| — | `A` (+) | **Pin 1** (`RS485 A`) |
| — | `B` (−) | **Pin 2** (`RS485 B`) |
| — | — | **Pin 7 und Pin 8 (7 V) UNBEDINGT UNBELEGT LASSEN!** |
| — | — | Pin 3 und Pin 6 nicht belegt |

> **Wichtig:** Ein eigenes Kabel verwenden, bei dem ausschließlich Pin 1 (A), Pin 2 (B) und Pin 4 (GND) belegt sind. Niemals ein Standard-Patchkabel mit Pin 7/8 (7 V) anschließen!

---

## 4. Erstes Flashen (ohne integrierten USB-Port)

Das WT32-ETH01 besitzt keinen USB-Anschluss. Zum ersten Flashen wird ein **3,3-V-USB-UART-Adapter** benötigt:

1. **Adapter verbinden (3,3 V Pegel! Keine 5 V auf TX/RX!):**
   - USB-UART `TXD` → WT32-ETH01 `RXD` (`IO3`)
   - USB-UART `RXD` → WT32-ETH01 `TXD` (`IO1`)
   - USB-UART `GND` → WT32-ETH01 `GND`
   - Eigene 5-V-Versorgung (mind. 1 A) an WT32-ETH01 `5V` / `GND` anschließen.
2. **Bootloader-Modus aktivieren:**
   - `IO0` mit `GND` verbinden.
   - `EN` kurz auf `GND` ziehen (Reset), um in den Flash-Modus zu booten.
3. **Firmware bauen & flashen:**
   ```bash
   pio run -t upload
   ```
4. **Normalbetrieb starten:**
   - Verbindung `IO0` ↔ `GND` **trennen**.
   - `EN` kurz auf `GND` ziehen (oder Strom aus/ein), damit die neue Firmware startet.
5. **Spätere Updates:** Erfolgen bequem über das Web-UI unter **Firmware (`/ota`)** mit automatischem Rollback.

---

## 5. Konfiguration & Web-Portal

- Nach dem ersten Start per Browser `http://<IP-Adresse>/` oder `http://solplanet-gateway.local/` öffnen.
- Beim ersten Aufruf wird ein **Admin-Passwort** festgelegt (gespeichert als gesalzener SHA-256-Hash im NVS, niemals im Klartext).
- **Recovery-Modus:** `GPIO32` (`CFG`) beim Einschalten auf `GND` halten → erzwingt temporär DHCP und setzt das Admin-Passwort **nur im RAM** zurück (NVS bleibt erhalten).

---

## 6. MQTT-Topics (Standard-Basis: `solplanet/asw2000`)

Alle Messwerte werden als **retained** veröffentlicht. Ungültige bzw. NaN-Werte (`0xFFFF`, `0x8000`, `0xFFFFFFFF`, `0x80000000`) werden **nicht** publiziert.

| Topic | Inhalt / Einheit |
| :--- | :--- |
| `solplanet/asw2000/availability` | `"online"` oder `"offline"` (mit Last Will) |
| `solplanet/asw2000/state` | JSON-Objekt mit allen gültigen Werten + `timestamp_ms` |
| `solplanet/asw2000/pac` | Wirkleistung (W) |
| `solplanet/asw2000/e_today` | Tagesertrag (kWh) |
| `solplanet/asw2000/e_total` | Gesamtertrag (kWh) |
| `solplanet/asw2000/status` | Gerätestatus (`0` Wait, `1` Normal, `2` Fault, `4` Checking) |
| `solplanet/asw2000/pv1_voltage` | PV1-Spannung (V) |
| `solplanet/asw2000/pv1_current` | PV1-Strom (A) |
| `solplanet/asw2000/grid_voltage` | Netzspannung L1 (V) |
| `solplanet/asw2000/grid_current` | Netzstrom L1 (A) |
| `solplanet/asw2000/grid_freq` | Netzfrequenz (Hz) |
| `solplanet/asw2000/error_code` | Fehlercode |
| `solplanet/asw2000/warning_code` | Warncode |
| `solplanet/asw2000/temp` | Lufttemperatur (°C) |

---

## 7. Testplan bei fehlender Antwort (Fehlersuche in Reihenfolge)

1. **Auto-Scan im Web-UI (`/diag`):** Knopf „Auto-Scan starten“ drücken. Testet systematisch Slave-ID (`3`, `1`), Baudrate (`9600`, `19200`, `38400`, `115200`) und `uart_swap_pins` (`aus`/`an`) ausschließlich mit FC `0x04` auf Register `31001`.
2. **`uart_swap_pins` umschalten:** Unter Konfiguration aktivieren/deaktivieren und speichern (wirkt sofort ohne Reboot).
3. **RS485 A/B am Kabel tauschen:** Falls Auto-Scan nichts findet, die beiden Datenleitungen A (Pin 1) und B (Pin 2) physisch tauschen und Auto-Scan erneut ausführen.
4. **Slave-ID prüfen:** Standard laut AISWEI-Doku ist `3`, häufige Alternative `1`.
5. **Baudrate prüfen:** `9600`, `19200`, `38400`, `115200` (8N1, keine Parität).
6. **Wortreihenfolge prüfen:** Falls 32-Bit-Werte (z. B. `pac`, `e_today`, `e_total`) unplausibel sind, „32-Bit High-Word zuerst“ in der Konfiguration umschalten.
7. **RS485-Modul & Verkabelung prüfen:** 3,3-V-Versorgung am Modul, gemeinsame Masse (`GND` an RJ45 Pin 4), keine Verbindung auf Pin 7/8, Wechselrichter ist tagsüber wach (DC-Spannung vorhanden).

---

## 8. Node-RED-Anbindung

- MQTT-In-Node auf `solplanet/asw2000/#` (oder gezielt `solplanet/asw2000/state` mit JSON-Parser) abonnieren.
- Broker-Host: IP des Gateways oder `solplanet-gateway.local`, Port `1883` (im eingebetteten Broker-Modus).
- Ein fertiger Beispielflow liegt unter [`docs/nodered_flow.json`](docs/nodered_flow.json).

---

## 9. ioBroker-Anbindung (InfluxDB & Grafana)

1. In ioBroker den Adapter **MQTT Client** (`mqtt-client`) installieren und mit dem Gateway (`solplanet-gateway.local:1883`) verbinden (oder im Gateway den **Client-Modus** aktivieren, falls ioBroker selbst als MQTT-Broker läuft).
2. Unter *Subscribe* das Pattern `solplanet/asw2000/#` eintragen.
3. Damit bestehende **InfluxDB-Datenpunkte** und **Grafana-Dashboards** (bisher vom Sonoff POWR316) ohne Umbau weiterlaufen:
   - Entweder per **Alias-Adapter** die bisherigen Datenpunkt-IDs (z. B. `alias.0.pv.power`) auf `mqtt-client.0.solplanet.asw2000.pac` und `e_today` / `e_total` umbiegen, **oder**
   - Ein kleines ioBroker-JavaScript/Blockly-Skript bei Änderung von `mqtt-client.0.solplanet.asw2000.pac` in den bestehenden Datenpunkt schreiben lassen (InfluxDB-History-Flag bleibt dann exakt auf der alten Measurement-ID).

---

## 10. MQTT-Broker-Testskript

```bash
python3 tests/test_mqtt_broker.py --host <GATEWAY-IP> --port 1883
# Mit gesetztem MQTT-Benutzer/Passwort:
python3 tests/test_mqtt_broker.py --host <GATEWAY-IP> --port 1883 --user <USER> --password <PASS>
```

---

## 11. Nicht getestete Teile & Annahmen

- **Kompilierung:** `pio run` (`espressif32@6.6.0`, ESP-IDF `5.2.1`) läuft fehlerfrei bis zum fertigen `.bin`-Image durch (RAM 31,0 %, Flash 38,6 %).
- **Auf realer Hardware (WT32-ETH01) getestet:** USB-Flash, Ethernet-DHCP-Bringup, Web-UI (Ersteinrichtung, OTA-Update inkl. Rollback-Bestätigung), eingebetteter MQTT-Broker (`tests/test_mqtt_broker.py` Tests 1, 2, 3, 5, 6 bestanden; Test 4 ohne gesetzten MQTT-Benutzer übersprungen).
- **Noch nicht auf realer Hardware getestet:** RS485-/Modbus-RTU-Kommunikation mit dem angeschlossenen Solplanet ASW2000S-S (Auto-Scan, Rohregister, Nachtverhalten), MQTT-Passwort-Ablehnung (Test 4) sowie der externe MQTT-Client-Modus.
- **Annahmen laut Protokoll:**
  - Standard-Baudrate `9600` (8N1) ist im AISWEI-PDF nicht explizit genannt und als konfigurierbarer Standard angenommen.
  - 32-Bit-Wortreihenfolge „High-Word zuerst“ ist als Standard angenommen und per Web-UI umschaltbar.
  - Einzelne Register (z. B. Temperaturen `31311`) könnten beim ASW2000S-S nicht bestückt sein; bei Exception `0x02` werden sie automatisch als nicht unterstützt markiert.
