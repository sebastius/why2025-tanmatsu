# Prestatie-onderzoek media.ccc.de-player (WHY2025 badge, ESP32-P4 v1.0)

Doel: zo veel mogelijk beelden per seconde uit de H.264-SD-streams van media.ccc.de (720x576, ~1,3 Mbit/s).
Bijgehouden zodat onderzoek niet dubbel gebeurt. Per item: wat, uitkomst, status.

## Uitgangssituatie (11 dec 2026)
- CPU 2x 360 MHz, PSRAM 32 MB op 150 MHz, L2 256 KB met regels van 64 B, L2-autoload aan.
- Core 1: alleen de H.264-decoder (FFmpeg 7.1.1), ~100% bezet. Core 0: netwerk, demux, audio, repack, UI; ~24% vrij.
- Scherm: ST7703, 720x720, MIPI-DSI video mode op ~61 Hz (DPI 47 MHz), twee framebuffers in PSRAM (RGB565).
- De ST7703 heeft geen eigen beeldgeheugen (alleen video mode), dus scanout leest ~63 MB/s uit PSRAM.
- Grens: PSRAM-latency (~1,1 us per cache-miss, gemeten), niet rekenkracht.
- Decoder: motion compensation ~45%, CABAC ~15%, IDCT/reconstructie ~8% (profiel core 1).

## Kosten van stream tot beeld/geluid (streamen)
| Onderdeel | Kosten |
|---|---|
| Netwerk (fetch/TLS 17%, lwIP 6%, SDIO ~12%) | ~35% core 0 bij taakstatistiek, in PC-profiel nauwelijks zichtbaar |
| Demux (libavformat mov) | ~5% core 0 (PC-profiel), ~11% volgens taakstatistiek |
| Audio AAC (decode + FFT/IMDCT) | ~20-35% core 0, 8,5 ms per AAC-frame |
| Video-decode | 100% core 1, ~105 ms per gedecodeerd frame |
| Repack I420 -> PPA-formaat | 10-15% core 0 (in banden, uit L2) |
| PPA kleur + rotatie | ~25 ms hardware per frame, 2% CPU, rotatie gratis |
| Scanout | 63 MB/s PSRAM continu |

## Geprobeerd: werkt
| Wat | Uitkomst |
|---|---|
| B-frames: alleen niet-referentie overslaan (Q_FAST, standaard) | basis |
| Achterstand -> alle B-frames weg (AVDISCARD_BIDIR) i.p.v. alleen niet-ref | drops 8/s -> ~3/s, ~8 fps |
| Repack in banden via draw_horiz_band, op core 0 uit gedeelde L2 | 7,6 -> 8,5 fps |
| WiFi (esp-hosted), lwIP en toetsenbordtaak vast op core 0 | streamen 59,4 -> 53,3 ms/pakket |
| esp-hosted RX-buffer naar PSRAM als intern vol (patch + PR) | geen assert meer |
| L2-autoload aan (vanaf core 1) | ~8% sneller (A/B: 56,0 / 51,6 / 55,4 ms/pakket) |
| Hete FFmpeg-functies in intern RAM (.dram1) | eerder gedaan, 28 functies / 50 KB |
| Scherm ~39 Hz (DPI 30 MHz = 240/8, bij init in BSP) | 2x A/B: 52,8/53,2 tegen 55,2/56,0 ms/pakket (~5%), +4% getoonde frames, PPA 21,8 tegen 23,8 ms. Klein maar echt. Flikkeren nog te beoordelen; BSP is gedeeld (launcher + alle apps). |

## Geprobeerd: werkt niet / niet de moeite
| Wat | Uitkomst |
|---|---|
| Prefetch via `lw zero` in FFmpeg videodsp | geen winst |
| Pixelklok wijzigen tijdens het draaien | beeld verschoven; NOOIT meer live doen |
| Audio niet decoderen (stilte) om PSRAM-concurrentie te meten | video slechts ~2 ms/pakket (4%) sneller |
| L1D-autoload erbij (ook core 1) | geen meetbaar verschil (56,2 / 54,8 / 53,1) |
| L2-cacheregels 128 B | **Geen winst**: als het werkt is de decoder even snel (54,1-54,7 ms/pakket, gelijk aan 64 B). Hogere seq-bandbreedte wordt opgeheven door hogere random-latency (motion compensation). Daarnaast een layout-afhankelijke fout: in sommige builds komen cache-writebacks naar PSRAM niet aan (aliasing; heap kapot, crash bij boot). MMU klopt (lineair); registers gelijk; trad op tussen memtest en einde van system_early_init in cpu_start, maar verdween toen daar meetpunten werden toegevoegd. Niet de oorzaak: ext bss, flashgrootte/-lezen, intern RAM-gebruik, esp-hosted. Niet verder onderzoeken. |
| Demux optimaliseren | core 0 heeft al 24% vrij, levert geen fps op |
| PPA met planair YUV of YUV422 | pas vanaf chip v3; op v1.0 alleen RGB of verweven YUV420 -> repack nodig |
| Frame-threading FFmpeg | eerder geprobeerd en verwijderd (cores wachten beide op PSRAM) |
| Deblocking overslaan | staat al aan: skip_loop_filter = ALL buiten Q_FULL (apply_quality) |
| AV_CODEC_FLAG2_FAST | doet in H.264 alleen iets voor deblocking over slicegrenzen; deblocking staat al uit -> geen effect |
| L2-cache 512 KB | niet haalbaar: kost 256 KB intern RAM, er is ~130 KB vrij en WiFi heeft intern DMA-geheugen nodig |
| CPU 400 MHz (getest op verzoek, 11 dec) | **Instabiel.** CPLL-code 10 geeft echt 399 MHz (cyclusteller), MEM 200/APB 100. Omschakelen tijdens het draaien beschadigt PSRAM-data (heap kapot, ook bij 'terug naar 360'). Via IDF bij het opstarten (tijdelijke patch rtc_clk.c/clk.c + DFS uit): boot, UI en WiFi werken, maar 3 van 3 runs crashen/hangen binnen seconden na start van het afspelen; 360 met dezelfde build foutloos. Spanning niet verhoogd (niet doen). Niet bruikbaar. |
| Frequentiebeheer (DFS 40-360) uit | geen verschil in decodeersnelheid (A/B/A: 37 / 43 / 43 ms/pakket met adaptief overslaan) |

## Rotatie (11 dec, 14:40)

- Sinds 0.1.1 draait het beeld mee met de badge (BMI270). De rotatie zit volledig in de PPA-stap naar het paneel:
  geen extra kopie, dus dezelfde kosten in elke stand. Bij een wissel tijdens video tekent `present_video` de UI
  rond de video twee frames opnieuw (beide framebuffers).
- `rotate_block` (de video als blok in het gedraaide paneel) is getest voor alle vier de PPA-hoeken met een
  tijdelijke zelftest: 60000 van de 60000 pixels gelijk aan de volledige rotatie, in alle vier.

## Externe bronnen
- lichenos #648 (perf lab op deze badge): PSRAM seq read 111 MB/s (64 B regels), 181 MB/s (128 B); 160 MHz geen winst, 200 MHz bitfouten; latency per regel is de grens.
- esp-codec-bench: FFmpeg H.264 op P4 vergelijkbaar met ons.
- cerebro-p4: PSRAM ~300 MB/s gedeeld; PPA ~33 ms per input-megapixel.

## Conclusie (11 dec, 10:30)
De decoder op core 1 is latency-gebonden op PSRAM. Alle goedkope knoppen zijn gedraaid; samen gaven ze ~7,6 -> ~8,5 fps
(plus ~5% met 39 Hz). Wat overblijft is PSRAM-concurrentie (audio ~4%, scanout ~5%) en inherente latency.
Verdere winst vraagt een andere bron (lagere resolutie), die media.ccc.de voor H.264 niet aanbiedt (alleen h264-sd/hd).

## Open ideeen
- PSRAM 200 MHz (lange termijn; bitfouten bij kolom 0x6C0).

## PSRAM 120 vs 200 MHz (2 jan 2027, 00:45-01:30)
Afspeeltest (MEDIACCC_AUTOTEST=1, /sd/mediaccc/test.mp4, 3 MB), zelfde build met de 120/200-keuze bij opstarten.
| Badge | Uitkomst |
|---|---|
| Eigen badge zonder mod, 120 MHz | stabiel, ~7,5-8,5 fps (gelijk aan dec 2026) |
| 99:f8 met PSRAM-voedingsmod, 200 MHz | crasht: 1e run na 12 s (load fault in ff_h264_decode_mb_cabac, pointer 0x6631c968), 2e run 6 resets in 90 s (ook PC 0x8f7a8dc6). Kapotte pointers: lijkt geheugencorruptie |
Streamen over wifi (MEDIACCC_AUTOTEST=stream) bleef op beide badges ~30 s bufferen, dus niet meetbaar (todo).
Let op: 99:f8 is ook de kaart die Quake op 120 MHz laat crashen; psram-test en Quake op 200 gaan er wel goed. Nog testen op de andere gemodde kaarten (7b:23, 7d:55) voor een conclusie over 200 MHz.
