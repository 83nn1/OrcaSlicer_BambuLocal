# OrcaSlicer_BambuLocal

**OrcaSlicer für Bambu-Lab-Drucker ohne Cloud.** Dieser Fork von [OrcaSlicer](https://github.com/OrcaSlicer/OrcaSlicer) bringt Funktionen, die es sonst nur bei Verbindung über die Bambu-Cloud gibt, in den LAN-Only-Modus. Der Drucker bleibt komplett im eigenen Netzwerk, und man muss trotzdem auf (fast) nichts verzichten.

## Worum geht es?

Bambu-Lab-Drucker lassen sich auf zwei Arten mit dem PC verbinden:

- **Cloud-Modus:** Drucker und Slicer laufen über die Server von Bambu Lab. Das braucht ein Bambu-Konto und eine Internetverbindung, dafür funktioniert alles.
- **LAN-Only-Modus:** Der Drucker spricht nur mit Geräten im eigenen Netzwerk, ohne Konto und ohne Internet. Viele wählen das aus Datenschutzgründen oder weil sie ihre Geräte nicht von einem fremden Server abhängig machen wollen.

Im LAN-Only-Modus fehlen bei Druckern wie dem P1S oder A1 aber wichtige Funktionen: Der Speicher (SD-Karte) lässt sich in OrcaSlicer nicht öffnen, Objekte können während des Drucks nicht übersprungen werden, und nach jedem Neustart muss man den Drucker neu auswählen. Diese Funktionen hängen nicht an der Hardware, sondern am Weg über die Cloud.

Dieser Fork holt sie in den LAN-Only-Modus zurück. Er spricht dafür direkt mit dem Drucker, über dieselben Schnittstellen, die der Drucker auch im LAN-Modus anbietet (FTPS für die SD-Karte, MQTT für Befehle).

## Was funktioniert im LAN-Only-Modus?

| Funktion | OrcaSlicer (Original) | Dieser Fork |
|---|:---:|:---:|
| Drucken über das Netzwerk, Kamera, Status | ✅ | ✅ |
| Speicher-Tab: Dateien auf der SD-Karte mit Vorschaubild, Druckzeit und Gewicht ansehen | ❌ | ✅ |
| Dateien von der SD-Karte herunterladen und löschen | ❌ | ✅ |
| Dateien vom PC auf die SD-Karte hochladen | ❌ | ✅ |
| Druck direkt von der SD-Karte starten | ❌ | ✅ |
| Richtiges Datum der Druckaufträge (der Drucker hat ohne Cloud keine verlässliche Uhr) | ❌ | ✅ |
| Gerade gestarteter Druck steht im Speicher-Tab sofort oben, mit Vorschaubild | ❌ | ✅ |
| Verbindung bleibt stabil, auch wenn der Drucker kurz nichts meldet | ❌ | ✅ |
| Objekte während des Drucks überspringen | ❌ | ✅ |
| Beim Start automatisch mit dem letzten Drucker verbinden (abschaltbar) | ⚠️¹ | ✅ |
| Desktop-Benachrichtigung, wenn ein Druck fertig ist, abbricht oder pausiert (abschaltbar) | ❌ | ✅ |
| Druckhistorie: im Speicher-Tab steht, wann eine Datei zuletzt gedruckt wurde, wie lange es gedauert hat und ob es geklappt hat; Sortierung „Zuletzt gedruckte zuerst“ und Knopf „Nochmal drucken“ im Gerät-Tab | ❌ | ✅ |
| Steuerung durch Claude: Claude in Claude Desktop bedient Orca (Filamente zuweisen, Einstellungen ändern, slicen, die Vorschau Schicht für Schicht und nach Linientyp prüfen; druckt nie selbst), standardmäßig aus | ❌ | ✅ |
| Bambu-Handy-App, Zugriff von unterwegs | ❌ | ❌ |

¹ Seit OrcaSlicer 2.5.0 verbindet sich auch das Original beim Start wieder, aber ohne Einstellung und mit einem LAN-Drucker nur, wenn es ihn beim Start schon im Netzwerk gefunden hat. Der Fork verbindet, sobald sich der Drucker meldet, und lässt sich abschalten.

Nicht möglich ist nur, was zwingend über die Server von Bambu Lab läuft: die Handy-App (Bambu Handy) und damit der Zugriff von außerhalb des eigenen Netzwerks.

## Für wen ist das?

- Für Besitzer eines Bambu-Lab-Druckers der Serien **P1** (P1P, P1S) oder **A1** (A1, A1 mini), die den Drucker im LAN-Only-Modus betreiben. Getestet ist alles an einem P1S.
- **X1C, X2D und H2C** (sowie andere X1- und H2-Drucker) bringen im LAN-Modus einen eigenen Dateidienst mit, über den schon das Original Speicher-Tab und Objekte überspringen anbietet. Der Fork nutzt diesen Weg weiter und weicht nur auf FTPS aus, wenn der Dateidienst nicht erreichbar ist. Automatisch verbinden funktioniert mit jedem Modell. Den neuen H3C unterstützt OrcaSlicer selbst noch nicht. An diesen Druckern ist nichts getestet, Details unter [Druckermodelle](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki/Druckermodelle).
- Für Windows (x64 und ARM64), macOS (Apple Silicon und Intel) und Linux (x86_64 und ARM64). Getestet wird unter Windows, die macOS- und Linux-Builds entstehen aus demselben Code, sind aber nicht an einem Drucker geprüft.

Drucker im Cloud-Modus verhalten sich wie im Original-OrcaSlicer. Abgesehen von den oben genannten Funktionen ist der Fork ein ganz normales OrcaSlicer und wird regelmäßig mit dem Original abgeglichen. Aktuelle Basis ist OrcaSlicer 2.5.4.

## Download

Der letzte gültige Build steht unter [Releases](https://github.com/83nn1/OrcaSlicer_BambuLocal/releases/latest), aktuell **V0.18.1** auf Basis von OrcaSlicer 2.5.4. Welche Version installiert ist, zeigen das Startfenster und *Hilfe → Über*. Direkt herunterladen:

| Windows | Installer | Portable |
|---|---|---|
| x64 | [OrcaSlicer_BambuLocal_Windows_x64_Installer.exe](https://github.com/83nn1/OrcaSlicer_BambuLocal/releases/latest/download/OrcaSlicer_BambuLocal_Windows_x64_Installer.exe) | [OrcaSlicer_BambuLocal_Windows_x64_portable.zip](https://github.com/83nn1/OrcaSlicer_BambuLocal/releases/latest/download/OrcaSlicer_BambuLocal_Windows_x64_portable.zip) |
| ARM64 | [OrcaSlicer_BambuLocal_Windows_arm64_Installer.exe](https://github.com/83nn1/OrcaSlicer_BambuLocal/releases/latest/download/OrcaSlicer_BambuLocal_Windows_arm64_Installer.exe) | [OrcaSlicer_BambuLocal_Windows_arm64_portable.zip](https://github.com/83nn1/OrcaSlicer_BambuLocal/releases/latest/download/OrcaSlicer_BambuLocal_Windows_arm64_portable.zip) |

| macOS und Linux | Download |
|---|---|
| macOS (Apple Silicon und Intel) | [OrcaSlicer_BambuLocal_macOS_universal.dmg](https://github.com/83nn1/OrcaSlicer_BambuLocal/releases/latest/download/OrcaSlicer_BambuLocal_macOS_universal.dmg) |
| Linux x86_64 | [OrcaSlicer_BambuLocal_Linux_x86_64.AppImage](https://github.com/83nn1/OrcaSlicer_BambuLocal/releases/latest/download/OrcaSlicer_BambuLocal_Linux_x86_64.AppImage) |
| Linux ARM64 | [OrcaSlicer_BambuLocal_Linux_aarch64.AppImage](https://github.com/83nn1/OrcaSlicer_BambuLocal/releases/latest/download/OrcaSlicer_BambuLocal_Linux_aarch64.AppImage) |

Die macOS-App ist nicht von Apple signiert. Nach dem Kopieren nach *Programme* blockiert macOS den ersten Start; im Terminal hilft `xattr -dr com.apple.quarantine /Applications/OrcaSlicer.app`. Die AppImage-Datei unter Linux vor dem ersten Start ausführbar machen (`chmod +x`).

## So geht's los

1. Am Drucker den **LAN-Only-Modus** einschalten und den **Access Code** notieren (am Druckerdisplay unter den Netzwerkeinstellungen).
2. OrcaSlicer_BambuLocal installieren oder die Portable-Version entpacken und starten.
3. Im Tab *Gerät* den Drucker hinzufügen und den Access Code eingeben.

Ab dann stehen Speicher-Tab, Objekte überspringen und die übrigen Funktionen zur Verfügung. Beim nächsten Start verbindet sich Orca von selbst wieder mit dem Drucker. Wer das nicht möchte, schaltet es unter *Einstellungen → Online → „Connect to the last used printer on startup“* ab.

## Mehr erfahren

Wie die einzelnen Funktionen arbeiten, was getestet ist und wie man den Fork selbst baut, steht im **[Wiki](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki)**:

- [Speicher-Tab (SD-Karte)](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki/Speicher-Tab)
- [Objekte überspringen](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki/Objekte-überspringen)
- [Automatisch verbinden](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki/Automatisch-verbinden)
- [Benachrichtigungen](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki/Benachrichtigungen)
- [Druckhistorie](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki/Druckhistorie)
- [Steuerung durch Claude](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki/Steuerung-durch-Claude)
- [Teststand](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki/Teststand)
- [Bauen, Versionen und Releases](https://github.com/83nn1/OrcaSlicer_BambuLocal/wiki/Bauen-und-Versionen)

---

Dies ist ein privates Projekt und steht in keiner Verbindung zu Bambu Lab. Original-Projekt: [OrcaSlicer/OrcaSlicer](https://github.com/OrcaSlicer/OrcaSlicer)
