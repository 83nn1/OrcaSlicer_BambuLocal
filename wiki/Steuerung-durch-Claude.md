# Steuerung durch Claude

Mit dieser Funktion kann Claude in Claude Desktop das geöffnete OrcaSlicer direkt bedienen. Man sagt Claude in normalen Worten, was passieren soll, und Claude erledigt es in Orca. Jede Änderung sieht man sofort im Fenster. Jeder Befehl von Claude ist ein einzelner Rückgängig-Schritt, man kann ihn also mit Strg+Z zurücknehmen.

Beispiele für Aufträge:

- „Gib allen Objekten, deren Name mit `Schraube` beginnt, Filament 3.“ (Das klappt auch bei über 1000 Objekten in einem Schritt.)
- „Der Winkel muss 20 kg tragen. Rechne nach und stell die Druckparameter so ein, dass er hält.“
- „Welches Material passt für ein Teil, das in der Sonne im Auto liegt?“
- „Mach ab 12 mm Höhe einen Farbwechsel.“
- „Slice Platte 2 und sag mir Druckzeit und Gewicht.“
- „Zeig mir einen Screenshot der Vorschau.“
- „Zeig mir nur die Stützen und Stützstruktur-Schnittstellen knapp unter der Modellunterseite.“

**Drucken startet Claude nie.** Claude kann höchstens den Sendedialog öffnen, und zwar nur, wenn man darum bittet. Den Druck startet man selbst.

## Einrichten

1. Claude Desktop installieren, falls es noch nicht installiert ist.
2. In Orca **Einstellungen > Online > Claude** öffnen und **„Steuerung durch Claude erlauben“** anhaken.
3. Auf **„In Claude Desktop installieren“** klicken. Ist Claude Desktop für `.mcpb`-Dateien eingetragen (macOS), öffnet es sich und fragt, ob die Erweiterung „OrcaSlicer (BambuLocal)“ installiert werden soll. Mit „Installieren“ bestätigen.
   Die Windows-Version aus dem Microsoft Store trägt sich dafür nicht ein. Dann öffnet Orca den Explorer mit der markierten Datei `OrcaSlicer-BambuLocal.mcpb` (im Temp-Ordner). Die Datei ins Fenster von Claude Desktop ziehen oder in Claude Desktop **Einstellungen > Erweiterungen > Erweiterte Einstellungen > Erweiterung installieren…** wählen und die Datei auswählen, danach die Installation bestätigen.

Das ist alles. Ab jetzt kann Claude Orca bedienen, solange Orca läuft und das Häkchen gesetzt ist. Ist Orca geschlossen, sagt Claude, dass es Orca nicht erreicht.

Nach einem Update von Orca braucht man die Erweiterung normalerweise nicht neu zu installieren. Kommen neue Befehle dazu, kennt Claude sie nach einem Neustart von Claude Desktop.

## Was Claude kann

- **Objekte und Teile:** auflisten, umbenennen, löschen, drehen, skalieren und verschieben; flach auf eine Fläche legen; automatisch ausrichten und anordnen; Modifier, negative Teile und Stützen-Blocker hinzufügen; Höhenbereiche anlegen; als STL exportieren
- **Filamente:** Filamente an Objekte und Teile zuweisen (auch nach Namensmuster, Platte oder bisherigem Filament), Filament-Slots anlegen, ändern und entfernen, die AMS-Belegung des verbundenen Druckers lesen
- **Einstellungen:** alle Prozess-, Filament- und Druckereinstellungen lesen und ändern, global oder nur für ein Objekt, ein Teil oder einen Höhenbereich; Profile wählen und als eigene Profile speichern
- **Platten:** anlegen, löschen, umbenennen, Druckbett-Typ und Druckreihenfolge einstellen, Objekte auf eine andere Platte verschieben
- **Mesh:** Farben, Stützen, Naht und Fuzzy Skin nach Regeln malen (z. B. „alles über 20 mm rot“), schneiden, teilen, boolesche Operationen, reparieren, vereinfachen, Text hinzufügen
- **Projekt:** 3MF öffnen und speichern, Modelle importieren, Rückgängig und Wiederholen
- **Slicen:** slicen und das Ergebnis lesen (Druckzeit, Filamentverbrauch, Gewicht, Warnungen); Pause, Farbwechsel und eigener G-Code pro Schicht
- **Screenshots** der 3D-Ansicht und der Vorschau, damit Claude das Ergebnis sieht, auf Wunsch ohne Legende, Schieberegler und Benachrichtigungen oder als vergrößerter Ausschnitt
- **Vorschau steuern:** Schichtbereich und Bewegungs-Schieberegler setzen, Farbschema wählen (Linientyp, Filament, Geschwindigkeit, Schichthöhe, …), einzelne Linientypen (z. B. nur Stützen und Stützstruktur-Schnittstellen), Fahrwege, Rückzüge, Nähte, Legende und einzelne Filamente ein- und ausblenden. Das ändert nur die Ansicht, nicht das Projekt, und bleibt so, bis man es in der Legende oder über Claude wieder ändert.

Bewusst nicht dabei sind Kalibrierungstests, der Gerät-Tab (außer dem Lesen der AMS-Belegung) und Orcas eigene Programmeinstellungen.

Bevor Claude ungespeicherte Arbeit verwirft (anderes Projekt öffnen, neues Projekt) oder Objekte löscht, die man nicht genannt hat, fragt es nach.

## Sicherheit

- Ohne das Häkchen ist die Schnittstelle aus.
- Orca hört nur auf `127.0.0.1`, ist also aus dem Netzwerk nicht erreichbar.
- Jede Anfrage braucht einen Zugangsschlüssel, den Orca bei jedem Start neu erzeugt. Er liegt in `claude_control.json` im Datenordner von Orca (unter Windows `%APPDATA%\OrcaSlicer`), und nur der eigene Windows-Benutzer kann die Datei lesen.
- Anfragen aus dem Webbrowser werden abgewiesen, so dass eine Webseite Orca nicht fernsteuern kann.

## Wenn es nicht klappt

- **Claude sagt, Orca sei nicht erreichbar:** Orca starten und prüfen, ob das Häkchen gesetzt ist.
- **Fehlermeldung beim Aktivieren, der Port sei belegt:** Ein anderes Programm benutzt Port 13619. Bei geschlossenem Orca kann man in `OrcaSlicer.conf` (im Datenordner) im Abschnitt `"app"` einen anderen Port eintragen, z. B. `"claude_control_port": "13620"`.
- **Das Installationsfenster von Claude Desktop schließt sich ohne Meldung:** Das ist ein bekannter Fehler einiger Store-Versionen von Claude Desktop ([mcpb#281](https://github.com/modelcontextprotocol/mcpb/issues/281)). Claude Desktop aktualisieren und es noch einmal versuchen.
- **Claude meldet, dass OrcaSlicer nicht rechtzeitig reagiert hat:** In Orca ist ein Dialog offen. Den Dialog schließen und den Auftrag wiederholen.

Im Log steht beim Start `Claude control: listening on 127.0.0.1:<Port>`.

Den technischen Aufbau beschreibt [docs/HLSD/control-interface.md](https://github.com/83nn1/OrcaSlicer_BambuLocal/blob/main/docs/HLSD/control-interface.md).
