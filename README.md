# Solplanet ASW2000S-S Ethernet-Gateway: MQTT & Modbus TCP (WT32-ETH01)

Standalone-Gateway auf Basis von **ESP-IDF 5.5 (C / FreeRTOS / PlatformIO)** für das **WT32-ETH01** Board (ESP32 + LAN8720A Ethernet). Es liest einen Solplanet/AISWEI-Wechselrichter (z. B. **ASW2000S-S**) über RS485 (Modbus RTU) aus, standardmäßig nur **lesend**, und stellt die Messwerte per kabelgebundenem Ethernet über MQTT (eingebetteter Broker oder externer Client) für **Node-RED**, **ioBroker**, **InfluxDB** und **Grafana** bereit. Zusätzlich macht ein **Modbus-TCP-Server** die Register des Wechselrichters direkt verfügbar, z. B. für **evcc**.

---

## 1. Zweck & Sicherheitsprinzipien

- **Kabel statt WLAN:** Ersetzt einen per WLAN angebundenen Sonoff POWR316 (Tasmota/MQTT) an Standorten mit instabilem Funknetz.
- **Standardmäßig nur lesend:** Das Gateway selbst fragt den Wechselrichter nur mit `0x04` (Read Input Registers) und im Diagnosemodus optional mit `0x03` (Read Holding Registers) ab. Auch der Modbus-TCP-Server lässt ab Werk nur diese beiden Funktionscodes durch. Schreibzugriffe (`0x05`, `0x06`, `0x0F`, `0x10`) werden abgelehnt, solange sie nicht in der Konfiguration ausdrücklich erlaubt sind.
- **Wartungsfreier Dauerbetrieb:** Task-Watchdog (15 s), Netzwerk-Selbstheilung (Neustart bei >10 Min. ohne IP), Dual-OTA mit automatischem Rollback (siehe Abschnitt 4).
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
5. **Spätere Updates:** Erfolgen bequem über das Web-UI unter **Firmware (`/ota`)**. Ein neues Image gilt erst als gültig, wenn es 120 s läuft und Ethernet eine IP-Adresse hat. Ohne IP startet das Gateway nach 5 Minuten neu, und der Bootloader kehrt zur vorherigen Version zurück. Ein Ausfall allein des Web-UI löst **keinen** Rollback aus.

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

## 7. Modbus TCP & evcc

Der Modbus-TCP-Server reicht Anfragen an den Wechselrichter weiter und ist ab Werk aktiv (Port `502`).

| Einstellung | Standard | Bedeutung |
| :--- | :--- | :--- |
| Server / Port | an / `502` | |
| Schreibzugriffe | **aus** | Erlaubt bei Bedarf `0x05`, `0x06`, `0x0F`, `0x10` |
| Schlaf-Cache | an | Schläft der Wechselrichter, werden zwischengespeicherte `0x04`-Werte geliefert, sonst Exception `0x0B` |
| IP-Allowlist | leer | Leer = **alle** Clients erlaubt. Empfehlung: nur die benötigten IPs eintragen, kommagetrennt |

Als Unit-ID werden `0`, `1`, `255` und die konfigurierte Slave-ID akzeptiert. Eine Verbindung ohne Anfragen wird nach 60 s geschlossen.

Beispiel für einen benutzerdefinierten PV-Zähler in **evcc** (so im Einsatz mit dem ASW2000S-S):

```yaml
type: custom
power:
  source: modbus
  uri: <GATEWAY-IP>:502
  id: 3
  timeout: 5s
  register:
    address: 1370
    type: input
    decode: int32
energy:
  source: modbus
  uri: <GATEWAY-IP>:502
  id: 3
  timeout: 5s
  register:
    address: 1304
    type: input
    decode: uint32
  scale: 0.1
```

---

## 8. Verbindungsgrenzen & Status-API

ESP-IDF 5.5.5 erlaubt 32 lwIP-Sockets (`CONFIG_LWIP_MAX_SOCKETS=32`). Seit 1.2.0 sind die Grenzen so verteilt (26 von 32 Sockets reserviert), dass kein Dienst die anderen aussperrt:

| Dienst | Clients gleichzeitig | Sockets gesamt |
| :--- | :--- | :--- |
| Web-UI / API | 8 (die am längsten ungenutzte Verbindung wird geschlossen) | 11 (8+3) |
| Modbus TCP | 4 | 5 (4+1) |
| MQTT-Broker | 8 | 9 (8+1) |
| mDNS | – | 1 |
| **Gesamt** | – | **26 von 32** |

Zusätzlich begrenzt `CONFIG_LWIP_MAX_ACTIVE_TCP=32` die gleichzeitig aktiven TCP-Verbindungen. Der IDF-Standard 16 reicht für 8 Web-, 4 Modbus- und 8 MQTT-Verbindungen nicht aus.

`GET /api/status` (Anmeldung nötig) liefert unter anderem:

| Feld | Bedeutung |
| :--- | :--- |
| `fw_version`, `uptime_s`, `reset_count`, `last_reset_reason` | Version, Laufzeit und Neustarts |
| `last_crash` | Letzter aufgezeichneter Absturz: Task, Grund, Laufzeit, Backtrace (ab 1.2.1, fehlt ohne Absturz). Auflösen mit `xtensa-esp32-elf-addr2line -pfiaC -e firmware.elf <Adressen>` und der `firmware.elf` derselben Version |
| `inverter_online`, `timeouts`, `crc_errors`, `exceptions` | Zustand der RS485-Verbindung; Zähler seit dem Start. `timeouts` steigt nachts normal an |
| `mbtcp_clients`, `mbtcp_req_total`, `mbtcp_req_rejected`, `mbtcp_bus_timeouts`, `mbtcp_cache_answers` | Modbus TCP |
| `mqtt_connected`, `mqtt_clients` | MQTT |
| `heap`, `min_free_heap`, `http_open` | Freier Speicher, Tiefststand und offene Web-Verbindungen (ab 1.1.4) |

---

## 9. Testplan bei fehlender Antwort (Fehlersuche in Reihenfolge)

1. **Auto-Scan im Web-UI (`/diag`):** Knopf „Auto-Scan starten“ drücken. Testet systematisch Slave-ID (`3`, `1`), Baudrate (`9600`, `19200`, `38400`, `115200`) und `uart_swap_pins` (`aus`/`an`) ausschließlich mit FC `0x04` auf Register `31001`.
2. **`uart_swap_pins` umschalten:** Unter Konfiguration aktivieren/deaktivieren und speichern (wirkt sofort ohne Reboot).
3. **RS485 A/B am Kabel tauschen:** Falls Auto-Scan nichts findet, die beiden Datenleitungen A (Pin 1) und B (Pin 2) physisch tauschen und Auto-Scan erneut ausführen.
4. **Slave-ID prüfen:** Standard laut AISWEI-Doku ist `3`, häufige Alternative `1`.
5. **Baudrate prüfen:** `9600`, `19200`, `38400`, `115200` (8N1, keine Parität).
6. **Wortreihenfolge prüfen:** Falls 32-Bit-Werte (z. B. `pac`, `e_today`, `e_total`) unplausibel sind, „32-Bit High-Word zuerst“ in der Konfiguration umschalten.
7. **RS485-Modul & Verkabelung prüfen:** 3,3-V-Versorgung am Modul, gemeinsame Masse (`GND` an RJ45 Pin 4), keine Verbindung auf Pin 7/8, Wechselrichter ist tagsüber wach (DC-Spannung vorhanden).

---

## 10. Node-RED-Anbindung

- MQTT-In-Node auf `solplanet/asw2000/#` (oder gezielt `solplanet/asw2000/state` mit JSON-Parser) abonnieren.
- Broker-Host: IP des Gateways oder `solplanet-gateway.local`, Port `1883` (im eingebetteten Broker-Modus).
- Ein fertiger Beispielflow liegt unter [`docs/nodered_flow.json`](docs/nodered_flow.json).

---

## 11. ioBroker-Anbindung (InfluxDB & Grafana)

1. In ioBroker den Adapter **MQTT Client** (`mqtt-client`) installieren und mit dem Gateway (`solplanet-gateway.local:1883`) verbinden (oder im Gateway den **Client-Modus** aktivieren, falls ioBroker selbst als MQTT-Broker läuft).
2. Unter *Subscribe* das Pattern `solplanet/asw2000/#` eintragen.
3. Damit bestehende **InfluxDB-Datenpunkte** und **Grafana-Dashboards** (bisher vom Sonoff POWR316) ohne Umbau weiterlaufen:
   - Entweder per **Alias-Adapter** die bisherigen Datenpunkt-IDs (z. B. `alias.0.pv.power`) auf `mqtt-client.0.solplanet.asw2000.pac` und `e_today` / `e_total` umbiegen, **oder**
   - Ein kleines ioBroker-JavaScript/Blockly-Skript bei Änderung von `mqtt-client.0.solplanet.asw2000.pac` in den bestehenden Datenpunkt schreiben lassen (InfluxDB-History-Flag bleibt dann exakt auf der alten Measurement-ID).

---

## 12. Testskripte

```bash
python3 tests/test_mqtt_broker.py --host <GATEWAY-IP> --port 1883
# Mit gesetztem MQTT-Benutzer/Passwort:
python3 tests/test_mqtt_broker.py --host <GATEWAY-IP> --port 1883 --user <USER> --password <PASS>

# Modbus TCP wie evcc abfragen
python3 tests/test_modbus_tcp_evcc.py --host <GATEWAY-IP> --duration 60

# Wechselrichter simulieren (pyserial nötig)
python3 tests/simulate_inverter.py --port /dev/ttyUSB0
```

Für den Simulator einen USB-UART-Adapter mit 3,3-V-Pegel ohne RS485-Modul anschließen: `TX` → `GPIO4`, `RX` → `GPIO33` (`485_EN`), `GND` → `GND`, `uart_swap_pins` aus.

---

## 13. Nicht getestete Teile & Annahmen

- **Kompilierung (1.2.0):** `pio run` (`pioarduino/platform-espressif32` `55.03.311` Release-URL, ESP-IDF `5.5.5`) läuft warnungsfrei durch (RAM 33,4 %, Flash 37,9 %; `firmware.bin` 745.520 Bytes).
- **1.2.1:** 8 KB statt 4 KB Stack für `mqtt_pub`, Reserve in `stack_min_free`, Absturzaufzeichnung `last_crash`. Kompiliert warnungsfrei. Per OTA von 1.2.0 am echten Wechselrichter eingespielt (evcc, Node-RED, Einstellungen erhalten). `mqtt_pub` braucht dort im Normalbetrieb 3936 Bytes, mit 4 KB blieben nur 160 Bytes frei. **Noch nicht geprüft:** ein echter Absturz mit `last_crash` und ein Dauerlauf.
- **Mit 1.2.0 auf einem WT32-ETH01 geprüft:**
  - OTA von 1.1.4 auf 1.2.0 mit dem alten Bootloader aus IDF 5.2.1, Einstellungen und Passwort bleiben erhalten.
  - Rollback: Netzwerkkabel nach dem Update gezogen, nach 5 Minuten läuft wieder 1.1.4.
  - `tests/test_mqtt_broker.py` Tests 1 bis 6, auch mit gesetztem Benutzer.
  - Überlast: 8 MQTT- und 4 Modbus-TCP-Clients plus 12 geöffnete Web-Verbindungen, alle Anfragen beantwortet.
  - Simulierter Wechselrichter (`tests/simulate_inverter.py`) mit `tests/test_modbus_tcp_evcc.py`, dazu Ausfall (Nacht) und Wiederkehr.
  - DHCP und feste IP, jeweils mit Neustart, feste IP auch mit OTA.
- **Mit 1.2.0 am echten Wechselrichter geprüft (ASW2000S-S über RS485):** OTA von 1.1.4 mit fester IP, Messwerte, evcc über Modbus TCP, Node-RED über MQTT und 10 offen gehaltene Web-Verbindungen.
- **Mit 1.2.0 noch nicht geprüft:** ein Dauerlauf über viele Stunden.
- **Im Einsatz mit einem ASW2000S-S (9600 Baud, Slave-ID 3, High-Word zuerst, `uart_swap_pins` an):** RS485-/Modbus-RTU-Abfrage über mehrere Tage und Nächte ohne Neustart (1.1.3), eingebetteter MQTT-Broker mit Node-RED, Modbus TCP mit evcc.
- **Mit 1.1.4 auf dem Gerät geprüft:** OTA-Update mit Gültig-Markierung, 10 offen gehaltene Web-Verbindungen bei weiter erreichbarer API, MQTT und Modbus TCP dabei stabil.
- **Mit einer früheren Version geprüft:** USB-Flash, Ethernet per DHCP, Ersteinrichtung im Web-UI, `tests/test_mqtt_broker.py` Tests 1, 2, 3, 5 und 6 (Test 4 ohne gesetzten MQTT-Benutzer übersprungen).
- **Noch nicht auf realer Hardware getestet:** externer MQTT-Client-Modus und erlaubte Schreibzugriffe über Modbus TCP.
- **Annahmen laut Protokoll:**
  - Standard-Baudrate `9600` (8N1) ist im AISWEI-PDF nicht explizit genannt, funktioniert aber mit dem ASW2000S-S.
  - 32-Bit-Wortreihenfolge „High-Word zuerst“ ist Standard, funktioniert mit dem ASW2000S-S und ist per Web-UI umschaltbar.
  - Einzelne Register (z. B. Temperaturen `31311`) könnten beim ASW2000S-S nicht bestückt sein; bei Exception `0x02` werden sie automatisch als nicht unterstützt markiert.
