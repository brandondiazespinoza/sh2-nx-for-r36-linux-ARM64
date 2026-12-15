================================================================
  SILENT HILL 2 - PORTMASTER (R36S / RG35XX PRO / ARM64)
================================================================

[ENGLISH] INSTALLATION IN 3 STEPS
---------------------------------
1. GENERATE sh2_recomp.so ON YOUR PC (Windows / macOS / Linux):
   - Download and extract SH2-Bin-Generator-<OS>.zip.
   - Run the generator and select your own "sh2pc.exe" file
     (Silent Hill 2 PC Enhanced Edition).
   - Once finished, you will get: GAME_FILE/sh2_recomp.so
   (You only need to do this once; port updates only replace "sh2".)

2. COPY THE PORT TO YOUR CONSOLE:
   - Copy "Silent Hill 2.sh" and the "SilentHill2/" folder into
     your SD card's "ports/" directory:
     * R36S (ArkOS / dArkOS):   /roms/ports/  (or /ports/)
     * RG35XX Pro (Knulli):     /roms/ports/
     * muOS: put "Silent Hill 2.sh" in ROMS/PORTS/ and the
       "SilentHill2/" folder in ports/

3. ADD sh2_recomp.so AND YOUR GAME FILES:
   - Copy your generated "sh2_recomp.so" into:
     ports/SilentHill2/sh2_recomp.so
   - Copy your Silent Hill 2 PC game files into:
     ports/SilentHill2/game/

STORAGE OPTIONS (CHOOSE WHAT TO COPY INTO game/)
------------------------------------------------
- FULL ENHANCED EDITION (~8.5 - 9.5 GB):
  Copy sh2pc.exe, sh2e.ini, language.ini, data/, and the entire
  sh2e/ folder.

- NO HD MOVIES (~5.5 - 6.5 GB):
  Same as Full, but SKIP sh2e/movie/ (the game falls back to the
  original videos in data/movie/).

- LITE / SPACE-SAVER (~3.0 - 3.5 GB, ideal for 480p screens):
  All EE code fixes (fog, shadows, audio, widescreen, camera)
  are built into sh2. To save gigabytes, copy:
  * sh2pc.exe, sh2e.ini, language.ini, and data/ (full folder)
  * From sh2e/, ONLY keep:
    - sh2e/pic/etc/start0*    (required for title screen layout)
    - sh2e/menu/mc/savebg*    (required for save screen layout)
    - sh2e/sound/             (recommended for EE audio/SFX)
    - sh2e/font/              (optional, small crisp fonts)
  You can omit sh2e/movie/, sh2e/bg/, sh2e/chr/, the rest of
  sh2e/pic/ and sh2e/menu/, sh2e/demo/, and sh2e/etc/.

DONE! Launch "Silent Hill 2" from Ports on your console.


================================================================

[ESPANOL] INSTALACION EN 3 PASOS
--------------------------------
1. GENERAR sh2_recomp.so EN TU PC (Windows / macOS / Linux):
   - Descarga y descomprime SH2-Bin-Generator-<Sistema>.zip.
   - Ejecuta el generador y selecciona tu archivo "sh2pc.exe"
     (Silent Hill 2 PC Enhanced Edition).
   - Al terminar obtendras el archivo: GAME_FILE/sh2_recomp.so
   (Solo se genera una vez; futuras actualizaciones solo cambian "sh2".)

2. COPIAR EL PORT A TU CONSOLA:
   - Copia "Silent Hill 2.sh" y la carpeta "SilentHill2/" dentro
     de la carpeta "ports/" de tu tarjeta SD:
     * R36S (ArkOS / dArkOS):   /roms/ports/  (o /ports/)
     * RG35XX Pro (Knulli):     /roms/ports/
     * muOS: copia "Silent Hill 2.sh" en ROMS/PORTS/ y la
       carpeta "SilentHill2/" en ports/

3. AGREGAR sh2_recomp.so Y LOS ARCHIVOS DEL JUEGO:
   - Copia el "sh2_recomp.so" que generaste dentro de:
     ports/SilentHill2/sh2_recomp.so
   - Copia los archivos de tu juego de PC dentro de:
     ports/SilentHill2/game/

OPCIONES DE ALMACENAMIENTO (QUE COPIAR EN game/)
-----------------------------------------------
- COMPLETA ENHANCED EDITION (~8.5 - 9.5 GB):
  Copia sh2pc.exe, sh2e.ini, language.ini, data/ y toda la
  carpeta sh2e/.

- SIN CINEMATICAS HD (~5.5 - 6.5 GB):
  Igual que la completa, pero OMITE sh2e/movie/ (usara los
  videos originales de data/movie/).

- LITE / AHORRO DE ESPACIO (~3.0 - 3.5 GB, ideal en 480p):
  Todos los fixes de codigo EE (niebla, sombras, audio,
  widescreen, camara) ya van dentro de sh2. Para ahorrar
  varios GB, copia solamente:
  * sh2pc.exe, sh2e.ini, language.ini y data/ (completa)
  * De sh2e/, conserva UNICAMENTE:
    - sh2e/pic/etc/start0*    (necesaria para pantalla de titulo)
    - sh2e/menu/mc/savebg*    (necesaria para pantalla de guardado)
    - sh2e/sound/             (recomendada para audio y SFX EE)
    - sh2e/font/              (opcional, fuentes limpias y ligeras)
  Puedes omitir sh2e/movie/, sh2e/bg/, sh2e/chr/, el resto de
  sh2e/pic/ y sh2e/menu/, sh2e/demo/ y sh2e/etc/.

LISTO! Ya puedes abrir "Silent Hill 2" desde Ports en tu consola.
================================================================
