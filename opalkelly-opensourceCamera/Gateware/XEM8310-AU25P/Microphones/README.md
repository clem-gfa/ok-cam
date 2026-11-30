# Microphones SPH0641LU4H-1 (64 micros, 32 lignes PDM) — XEM8310 / DARWIN

Etat : **etude et prototype** (pas encore de gateware). Contenu :

- `mic_pins.xdc` : contraintes de broches (33 signaux sur le connecteur **MC2** de la XEM8310).
- `sim/pdm_chain.py` : modele de la chaine de decimation PDM -> PCM (numpy uniquement).
- `rtl/` : `mic_clkgen.v` (horloge PDM, sequence standard puis ultrason, strobes d'echantillonnage), `pdm_capture.v` (32 lignes -> 64 bits), `cic_bank.v` (64 CIC ordre 5, R=12, 19 bits), `fir_bank.v` (FIR de decimation x2, 73 coefficients Q17 symetriques, 8 voies x 8 canaux, 1 multiplieur par voie), `fir_coeffs.vh` (genere par `sim/gen_fir_coeffs.py`), `audio_packetizer.v` (paquets de 4096 octets pour le PC), `ts_unit.v` (base de temps commune audio/video), `mic_subsystem.v` (assemble le tout derriere des interfaces FrontPanel : WireIn 0x01, WireOut 0x20-0x23 (0x23 = occupation du FIFO audio en mots), pipe 0xA1).
- `mic_timing.xdc` : contraintes (faux chemins sur les pads micros, delai reglé par SD).
- `../IMX219/add_mics.tcl` : ajoute le sous-systeme micros au projet IMX219 (voir « Integration Vivado »).
- `sim/run.sh [SD] [INVERT]` : simulation iverilog (64 micros modelises avec les timings de la datasheet) + comparaison bit a bit avec le modele Python.

## Etat de la verification (simulation uniquement, pas encore sur carte)
- Capture + CIC : 64/64 canaux identiques au modele, horloge normale et inversee.
- Fenetre de delai d'echantillonnage SD (96 MHz) : 0-2 echec, **3 a 8 OK** ; valeur par defaut 7 (a recaler sur la carte, le modele ne connait pas les delais de routage).
- FIR (`sim/run_fir.sh`) : 64/64 canaux identiques au modele entier, cadence reelle (une entree toutes les 240 cycles a 96 MHz, 336 cycles de calcul pour 480 disponibles a 96 MHz ; avec la vraie horloge 99,96 MHz / 22, 528 disponibles). Gain verifie : sinus 0,5 -> crete 3,98 M (attendu 3,98 M), pleine echelle sans depassement des 24 bits.
- Paquets (`sim/run_audio.sh`) : en-tetes, charge utile, horodatages et abandon de paquets entiers quand le PC ne lit plus (45 paquets source, 9 abandonnes, seq avec trous, flag « perdu » coherent, aucun paquet tronque).
- Bout en bout (`sim/run_subsystem.sh`) : 64 micros modelises -> `mic_subsystem` -> pipe 0xA1 lue par un « PC » (blocs de 1024 mots) : 6 paquets, 126 instants, **64/64 canaux identiques** au modele (CIC puis FIR entiers), aucun paquet abandonne, statut `0x7` (run, ultra, locked).
- Logiciel PC (C++, `Software/Cxx/src/AudioStream.h` + `AudioPipe.h`, test `Software/Cxx/tests/audio_stream_test.cpp`, `-DBUILD_TESTS=ON`) : decodage des paquets, fichier **WAV RF64 64 canaux 24 bits** (valide au-dela de 4 Go, relu correctement par `ffprobe`), trous de `seq` remplaces par du silence et comptes, fichier `.csv` des horodatages par paquet (alignement avec la video), fenetre des derniers echantillons pour l'affichage. Teste hors materiel avec une pipe simulee (48 paquets dont 3 perdus). `AudioPipeOverClassicDataPort` (lecture reelle de la pipe 0xA1) n'est pas compile ici (pas de SDK FrontPanel).
- Non fait : egalisation par micro, interface graphique (formes d'onde).

## Integration Vivado (`IMX219/add_mics.tcl`, NON TESTE sous Vivado)
```
set fpdir <chemin du FrontPanel Vivado IP>
set with_mics 1
source project.tcl
```
Sans `with_mics`, le projet camera est inchange. Le script ajoute : le FIFO audio (horloges independantes, 32768 x 32 = 128 Kio, ~3,6 ms de flux), la sortie `clk_wiz_0/clk_out2` (99,96 MHz) comme horloge micros, **sans second MMCM** (un second MMCM sur okClk echoue au placement : Place 30-718, cascade MMCM -> BUFGCE -> 2 MMCM) ; horloge PDM = 99,96 / 22 = 4,544 MHz (maxi du micro : 4,8 MHz), fs = 189,3 kS/s, `mic_subsystem`, les endpoints FrontPanel et les ports `mic_clk` / `mic_data[31:0]`, `mic_pins.xdc` et `mic_timing.xdc`. Points a verifier au premier essai : noms des pins d'interface du FrontPanel (`wirein01`, `wireout20..22`, `btpipeouta1`), parametres du FIFO, DRC de banque (VIO3).
Mise en service : VIO3 = 1,8 V, ecrire WireIn 0x01 = reset (0x2) puis enable | SD<<8 (SD = 7 au depart), lire WireOut 0x20 (bit0 run), puis lire la pipe 0xA1 avec le meme bloc que `BLOCK_WORDS` de `mic_subsystem` (defaut 256 mots = 1024 octets, comme la video ; le PC lit des multiples de 4096 octets = 1 paquet).
Le debut de trame video est detecte par `axis_sof_monitor.v` (observateur AXI-Stream sur le flux vers le VDMA, simulation `sim/tb_sof.v` OK) : `add_mics.tcl` le branche sur `axi_vdma_0/S_AXIS_S2MM` ; si ce branchement echoue, le script le signale et tient `vsof` a 0 (`vcnt` reste 0).

## Transport vers le PC (choix propose)
Une **seconde pipe FrontPanel a blocs, adresse 0xA1** (`CONFIG.BTPO.COUNT {2}`, `BTPO.ADDR_1 {0xA1}`), alimentee par un FIFO comme `axis_to_btpipeout_shim` (video, 0xA0), avec `space_ok` = FIFO libre >= 1024 mots. Bloc de 4096 octets = 1 paquet. Debit : 21 instants/paquet x 192 octets, ~9,5 k paquets/s = ~39 Mo/s.
Format du paquet (1024 mots 32 bits, little-endian) : 8 mots d'en-tete (magic `MIC1`, seq, horodatage 64 bits du 1er instant, nsamp + flags, nombre de debuts de trame video, horodatage du dernier debut de trame video), puis 21 x 48 mots (64 canaux x 24 bits, canal c aux bits [24c +: 24]), puis 8 mots de bourrage. Voir l'en-tete de `rtl/audio_packetizer.v`.
Synchro video : `ts_unit` mesure, sur la meme horloge que l'audio, le debut de chaque trame video (SOF, hors domaine d'horloge, incertitude de quelques cycles). **A faire** : brancher son `vsof` sur le debut de trame du flux camera (le SOF du flux AXI-Stream vers le VDMA) et exposer la frequence de l'horloge audio (ticks par seconde) sur un registre.


## Parametres retenus (voir datasheet Knowles, rev. B)
- Mode **ultrason** : horloge 3,072 a 4,8 MHz. Choix : **99,96 MHz / 22 = 4,544 MHz** (horloge deja presente dans le design, rapport cyclique 50 %) ; mode standard de demarrage : 99,96 / 44 = 2,272 MHz (< 2,475 MHz).
- Bande utile **80 kHz** (reponse ultrason specifiee seulement jusqu'a 80 kHz, avec un pic de ~+14 dB vers 25 kHz : egalisation necessaire).
- Decimation x24 : CIC ordre 5 R=12 (19 bits) -> 378,6 kS/s, puis FIR (63 + 10 coefficients) decimation 2 -> **189,3 kS/s**, 24 bits (bande utile 80 kHz : -1,2 dB a 80 kHz, -8,6 dB a 100 kHz).
- Debit utile : 64 x 189,3 kS/s x 3 octets = **36,3 Mo/s** (24,2 Mo/s en 16 bits). Un paquet = 21 instants = 528 ticks x 21 ; ~9 k paquets/s.
- Datasheet : ne pas demarrer directement en mode ultrason (ni sortir du sleep vers l'ultrason) : demarrer l'horloge en mode standard (1,024 a 2,475 MHz), puis passer a 4,8 MHz (delai de changement de mode 10 ms). Rapport cyclique 48-52 % au-dessus de 2,4 MHz.
- Micro « haut » (SELECT = VDD) : donnee sur front montant, a capturer sur front descendant ; micro « bas » (SELECT = GND) : l'inverse. `tDD` = 18 a 40 ns.

## Point d'attention : tension des banques
Les banques HD **86 et 87** (MicData5..32 et MicClock) ont leur VCCO sur **VIO3** (3,3 V par defaut d'apres DARWIN), la banque **84** (MicData1..4) sur VIO2. Les micros sont alimentes en 1,8 V (VOH min = VDD - 0,45 V = 1,35 V) : en LVCMOS33, VIH min = 2 V, la lecture est donc **non fiable**. Il faut regler VIO3 a 1,8 V (le module a un regulateur VIO3 pilote comme VIO2 ; le nom exact du reglage FrontPanel est a verifier) et verifier que rien d'autre sur DARWIN ne depend d'un VIO3 a 3,3 V. Le XDC est ecrit en LVCMOS18.
Autres points a verifier : les buffers d'horloge `SN74LVC1GU04` sont des inverseurs (polarite), et les lignes de donnees sont reparties sur 3 banques.

## Resultats du modele (sim/pdm_chain.py)
Modulateur sigma-delta generique d'ordre 2 : valide les filtres, **pas** le bruit du micro reel.

| Frequence | Gain |
|---|---|
| 1 / 10 / 25 / 40 kHz | 0,0 / -0,02 / -0,08 / -0,19 dB |
| 60 / 79 kHz | -0,45 / -1,03 dB |

Repliement : tons a 125 et 140 kHz attenues d'environ 73 dB une fois replies. La compensation du CIC (11 coefficients) reste a affiner (bord de bande a -1 dB, leger exces a 80 kHz).

## Brochage (MC2 -> FPGA)
| Signal | Broche MC2 | Net XEM8310 | Broche FPGA | Banque |
|---|---|---|---|---|
| MicClock | 17 | B87_L6P_HDGC | F14 | 87 |
| MicData1 | 66 | B84_L11N | AA13 | 84 |
| MicData2 | 64 | B84_L11P | Y13 | 84 |
| MicData3 | 62 | B84_L7N_HDGC | AA15 | 84 |
| MicData4 | 60 | B84_L7P_HDGC | Y15 | 84 |
| MicData5 | 58 | B86_L5N_HDGC | G9 | 86 |
| MicData6 | 56 | B86_L5P_HDGC | G10 | 86 |
| MicData7 | 54 | B86_L6N_HDGC | F9 | 86 |
| MicData8 | 52 | B86_L6P_HDGC | F10 | 86 |
| MicData9 | 50 | B86_L2N | J10 | 86 |
| MicData10 | 48 | B86_L2P | J11 | 86 |
| MicData11 | 46 | B86_L10N | A9 | 86 |
| MicData12 | 44 | B86_L10P | B9 | 86 |
| MicData13 | 42 | B86_L7N_HDGC | E10 | 86 |
| MicData14 | 40 | B86_L7P_HDGC | E11 | 86 |
| MicData15 | 38 | B86_L11N | A10 | 86 |
| MicData16 | 36 | B86_L11P | B10 | 86 |
| MicData17 | 32 | B87_L1N | H12 | 87 |
| MicData18 | 30 | B87_L1P | J12 | 87 |
| MicData19 | 28 | B87_L11N | A12 | 87 |
| MicData20 | 26 | B87_L11P | A13 | 87 |
| MicData21 | 24 | B87_L8N_HDGC | D13 | 87 |
| MicData22 | 22 | B87_L8P_HDGC | D14 | 87 |
| MicData23 | 20 | B87_L9N | C13 | 87 |
| MicData24 | 18 | B87_L9P | C14 | 87 |
| MicData25 | 16 | B87_L3N | G14 | 87 |
| MicData26 | 14 | B87_L3P | H14 | 87 |
| MicData27 | 12 | B87_L2N | H13 | 87 |
| MicData28 | 10 | B87_L2P | J13 | 87 |
| MicData29 | 9 | B87_L4P | J15 | 87 |
| MicData30 | 11 | B87_L4N | J14 | 87 |
| MicData31 | 13 | B87_L12P | B14 | 87 |
| MicData32 | 15 | B87_L12N | A14 | 87 |

## Appli TypeScript (`Software/FP-Platform`)
- `src/AudioStream.ts` : decodage des paquets, WAV RF64 64 canaux 24 bits **par segments** (60 s par defaut), CSV d'horodatage, trous remplaces par du silence, fenetre d'affichage ; testé en Node (`npm run test:audio`, relu par `ffprobe`).
- `src/AudioPipe.ts` : pipe 0xA1 + WireIn 0x01 / WireOut 0x20-0x23 ; `micPresent()` verifie que le bitfile contient les micros (sinon lire la pipe bloquerait la file du device).
- `src/OpfsStorage.ts` : l'hote FrontPanel refuse `showSaveFilePicker` / `showDirectoryPicker` ; on ecrit dans l'OPFS (~320 Mo/s, quota ~6 Go) et on exporte chaque segment termine par `<a download>` (un `File` de l'OPFS, pas un Blob en memoire : celui-ci arrive vide). Les 4 derniers fichiers exportes restent dans l'OPFS puis sont supprimes.
- `src/AudioPanel.tsx` : bouton « Audio » (en bas a gauche) -> panneau avec demarrage/arret des micros, 64 formes d'onde glissantes (8 x 8, enveloppe min/max, fenetre 5/20/100 ms, gain x1..x512), enregistrement.
- **Entrelacement audio/video** : une image video est lue en un seul transfert de plusieurs dizaines de ms, alors que le FIFO audio ne contient que quelques ms. `AxiStreamOverClassicDataPort` lit donc les gros transferts par tranches de 128 Kio et appelle `AudioRecorder.pump()` entre deux tranches (lecture de ce qui est disponible, sans attente, grace a l'occupation du FIFO lue sur le WireOut 0x23). Sans cela, presque tous les paquets audio seraient perdus des que la video tourne.
- Non teste sur le materiel (le gateware micros n'est pas encore construit/valide).

### Pertes de paquets (premiere mesure sur carte)
Premiere mesure : 18 % de paquets perdus avec un dessin lourd, puis 7,9 % apres allegement du dessin ; le compteur FPGA `dropped` (~30 900) est presque egal aux paquets perdus cote appli (~31 300) : ce sont des **debordements du FIFO du FPGA** (3,6 ms de marge), pas des erreurs de transport. Le panneau affiche maintenant le plus long intervalle entre deux services de l'audio (`host gap max`) et le nombre d'intervalles de plus de 3 ms. Remede materiel : FIFO plus profond (`set mic_fifo_aw 16` ou `17` avant `source project.tcl`, 256 Kio ~7 ms / 512 Kio ~14 ms, a verifier cote BRAM) ; remede logiciel : moins de travail sur le thread principal de la page pendant l'acquisition.

### Tampon en anneau en DDR4 (`USE_DDR = 1`, defaut de `add_mics.tcl`)
Mesure sur carte avec FIFO de 256 Kio (`mic_fifo_aw 16`) : 11,4 % de paquets perdus, blocage maximal de la page 226 ms, ~1140 blocages de plus de 3 ms en 38 s (un par image video) : un FIFO de quelques ms ne suffit pas. Les paquets passent donc par la DDR4 :
```
paquetiseur -> FIFO d'entree (32 -> 128 bits, FWFT) -> [AXI ecriture] anneau en DDR4 [AXI lecture] -> FIFO de sortie (128 -> 32 bits) -> pipe 0xA1
```
- `rtl/audio_ddr_ring.v` (module de reference du block design **a une seule horloge**, separe de `mic_subsystem` : dans un module a plusieurs horloges Vivado associait `m_axi` a deux horloges, BD 41-1732 / 41-237) : maitre AXI4 128 bits dans le domaine `c0_ddr4_ui_clk`, une rafale de 256 beats (= 1 paquet de 4 Kio, alignee 4 Kio) par transaction, anneau de 2^`mic_ring_aw` paquets (14 -> 64 Mio -> ~1,8 s de flux) a `0xA0000000` (plage de la DDR4, loin des tampons video). Un paquet n'est compte qu'apres la reponse d'ecriture ; un paquet n'est abandonne (entier) que si l'anneau est plein.
- Reset : les FIFO ne sont vides que lorsque l'anneau est au repos (jamais en pleine rafale AXI, ce qui bloquerait le bus DDR4 de la video).
- `add_mics.tcl` cree l'instance `audio_ddr_ring_0`, l'ajoute comme 3e maitre de `smartconnect_0` (S02_AXI), la connecte a `c0_ddr4_ui_clk` / au reset de la DDR4 comme le VDMA, relie 13 signaux simples a `mic_subsystem_0` et assigne l'espace d'adresses de la DDR4. `set mic_use_ddr 0` retablit l'ancien chemin (un seul FIFO).
- WireOut 0x24 = {pic, courant} de paquets dans l'anneau (le panneau affiche le retard maximal en ms).
- Simulation : `sim/run_subsystem_ddr.sh` (modele AXI a delais aleatoires, anneau de 16 paquets, le « PC » s'arrete ~12 paquets) : 24 paquets, 64/64 canaux identiques au modele, 0 paquet abandonne, 0 erreur AXI ; `sim/tb_ddr_ring.v` : plusieurs tours d'anneau, paquets abandonnes entiers quand tout est plein.
- **FIFO du chemin DDR4 = macros XPM** (`rtl/fifo_audio_stage.v` 32 -> 128 bits FWFT, `rtl/fifo_audio_out.v` 128 -> 32 bits) : l'IP FIFO Generator de cette version de Vivado refuse une largeur de lecture differente de la largeur d'ecriture par script (`Output_Data_Width` desactive, meme en plusieurs etapes). Le `rst` d'un `xpm_fifo_async` est synchrone a son `wr_clk` : chaque FIFO est remis a zero dans le domaine de son horloge d'ecriture, uniquement quand l'anneau est au repos. La simulation utilise `sim/fifo_ddr_models.v` (memes interfaces) : les macros XPM elles-memes ne sont pas simulees ici.
- **Non teste sous Vivado ni sur la carte** : l'inference de l'interface `m_axi`, les macros XPM (parametres, `USE_ADV_FEATURES`), le 3e port du smartconnect.

### Premiere mesure avec l'anneau DDR4 : debit de lecture insuffisant
Mesure : 189 777 paquets recus en ~40 s (19 Mo/s pour 36 Mo/s produits), anneau plein (16 382 paquets au pic = 1,8 s de retard), 47 % de paquets perdus. L'anneau absorbe les blocages mais pas un **debit de lecture moyen inferieur a la production** : il se remplit jusqu'a deborder. Cause : en passant a la DDR4 le FIFO cote PC (pipe 0xA1) etait tombe a 32 Kio (8 paquets) : une lecture ne pouvait plus ramener que 8 paquets, et le surcout fixe de chaque lecture (aller-retour USB + traitement JS) empechait de tenir le debit. Corrections : FIFO de sortie de 128 Kio (8192 beats : `fifo_audio_out.v`, `OUT_DEPTH` de l'anneau), lectures de jusqu'a 32 paquets ; cote appli : decodage plus leger (pics min/max sans anneau brut, `keepRaw`), mode « rattrapage » sans enregistrement (`catchUp` : le PC est en retard -> seul le dernier paquet de chaque lecture est decode, l'affichage montre le present au lieu d'un retard croissant), et mesure de l'occupation (temps pipe / decodage, debit en Mo/s).

### Enregistrement : quota de stockage et ecriture par blocs
Constat sur carte (enregistrement de ~60 s) : `The operation failed because it would cause the application to exceed its storage quota` (quota de l'OPFS, ~6 Go, entame par d'anciens segments de ~2,2 Go et les fichiers de test gardes en attente), puis 20 % de paquets perdus : l'erreur d'ecriture interrompait la boucle de lecture audio, l'anneau DDR4 se remplissait (1,8 s) et le FPGA abandonnait des paquets. De plus chaque paquet de 4 Kio etait ecrit par un appel asynchrone attendu (~9000/s : decodage a 26 %). Corrections (appli seulement) : ecriture par blocs de 1 Mio dans une file **non attendue** par l'acquisition (`AudioRecorder`), segments fermes en arriere-plan, file limitee a 64 Mio (au-dela : l'enregistrement s'arrete, pas l'acquisition), **une erreur de disque ou de quota arrete l'enregistrement avec un message, jamais l'acquisition** ; segments de 20 s (~730 Mo) ; purge des fichiers `okcam_*` de l'OPFS et controle de la place disponible au demarrage de l'enregistrement ; 2 fichiers (le dernier segment exporte) gardes dans l'OPFS au lieu de 4.

## Application C++ (wxWidgets, `Software/Cxx`) : meme fonctionnalites que l'appli TypeScript
Boutons « Microphones... » et « User I/O... » au bas de la colonne de reglages (visibles quand une XEM8310 + IMX219 est connectee) ; fenetres flottantes redimensionnables (`gui/AudioFrame.*`, `gui/UserIoFrame.*`, sans dependance au SDK).
- **Coeur** (`src/AudioStream.h`, port du `AudioStream.ts`) : `AudioCapture` sans thread propre, appele depuis le thread camera ; pics min/max par bloc pour l'affichage, mode rattrapage (`catchUp`, juge sur l'anneau DDR4), mesure du temps pipe/decodage et du debit ; **enregistrement par blocs de 1 Mio ecrits par un thread dedie** (jamais attendu par l'acquisition), segments (60 s) fermes en arriere-plan, une erreur ou un disque plein arrete l'enregistrement et non l'acquisition, verification de l'espace disque (`audioDiskSpaceOk`), dossier choisi par l'utilisateur (pas de quota ni d'export : fichiers ecrits directement).
- **Pipe et controle** (`src/AudioPipe.h`) : pipe 0xA1, WireIn 0x01, WireOut 0x20-0x24, `micPresent()` (verifie que le bitfile contient les micros avant de lire la pipe).
- **Entrelacement audio/video** (`AxiStreamOverClassicDataPort::setBetweenChunksHook`) : les gros transferts video sont lus par tranches de 128 Kio, l'audio est servi entre deux tranches ; le thread camera (`CameraWorker`) sert aussi l'audio quand aucune video n'est lue. `GuiCameraBackend` expose `audioStart/Stop/Pump/Counters`, `userIo()`.
- **I/O** (`src/UserIoDriver.h`) : interface `IUserIo`, mode simule (`SimulatedUserIo`) si le bitfile n'a pas le bloc GPIO.
- **Tests hors materiel** (`-DBUILD_TESTS=ON`) : `audio_stream_test` (flux synthetique, trous, segments, ecriture par blocs, panne de disque, rattrapage, relu par `ffprobe` ; propre sous ThreadSanitizer et ASan/UBSan), `mic_control_test` (usage de l'API FrontPanel contre un faux port), `user_io_test`, `gui_smoke_test` (dessine les 64 formes d'onde dans un bitmap memoire et verifie les pixels, mode simule des I/O ; sous `xvfb-run`).
- **Non verifie** : la compilation de `main_gui.cpp` / `GuiCameraBackend.cpp` avec le vrai SDK FrontPanel (verifiee seulement avec un en-tete factice : aucune erreur dans les ajouts) et tout essai sur la carte.

### Enregistrement video (application C++)
Bouton « Record video... » dans la colonne de reglages (toute camera ; ecrit directement dans un dossier choisi). Avec les micros en marche, l'audio est enregistre en meme temps avec le meme nom de session (`okcam_AAAAMMJJ_HHMMSS_video.mp4` a cote de `..._000.wav` / `.csv`).
- `src/VideoRecorder.h` : les images lues par le thread camera sont copiees dans une file (jamais d'attente : une file pleine -> images **abandonnees et comptees**), un thread dedie les ecrit. H.264 (libx264, ultrafast, CRF 20, `.mp4`) via **ffmpeg** s'il est installe (`ffmpeg` dans le PATH ou variable `OKCAM_FFMPEG`) ; sinon MJPEG, ou **brut** (`.rgb24`, ~190 Mo/s en 1080p30 : disques rapides seulement). `OKCAM_VIDEO_CODEC` = auto | h264 | mjpeg | ffv1 | raw. Un changement de resolution ouvre un nouveau fichier (`_p01`).
- `<session>_video.csv` : une ligne par image (`frame, host_ms, audio_ts, sof_count, sof_ts, audio_seq`) avec l'horloge FPGA connue du cote audio au moment de la lecture, et `<session>_video_info.txt` (format, encodeur, frequence de l'horloge FPGA). **Limite** : le materiel ne dit pas de quel debut de trame vient une image donnee ; `sof_count` donne l'ordre des debuts de trame, et le decalage constant entre une image et son debut de trame (quelques images de latence) se calibre une fois avec un evenement visible ET audible (un clap devant la camera). Une etiquette de trame dans le flux video (gateware) supprimerait cette etape.
- Teste hors materiel (`tests/video_recorder_test.cpp`, propre sous ThreadSanitizer) : H.264 relu par `ffprobe` (60 images, 320x240), flux brut octet pour octet, CSV, changement de resolution, encodeur lent (100 appels en moins de 1 ms, images abandonnees), panne d'ecriture, repli sans ffmpeg.

### Préfixe des noms de fichiers (application C++)

Le champ « File name prefix » (colonne de réglages) et « File prefix » (fenêtre Microphones) sont synchronisés et
mémorisés (wxConfig `okcam-gui`, avec le dernier dossier). Noms produits :
`<préfixe>_<AAAAMMJJ>_<HHMMSS>_video.*` (+ `_NNN.wav/.csv` pour l'audio enregistré en même temps) et
`<préfixe>_audio_<AAAAMMJJ>_<HHMMSS>_NNN.wav` pour l'audio seul. Le préfixe est nettoyé : espaces → `_`, caractères
interdits (`/ \ : * ? " < > |`) supprimés, 64 octets max, vide → `okcam`.

### Taille des fichiers enregistrés (application C++)

**Audio** (fenêtre Microphones, « Recorded files ») : fréquence d'échantillonnage ÷1 / ÷2 / ÷4 / ÷8 et 24 ou 16 bits. Le flux
complet fait 36,3 Mo/s (131 Go/h). Débits obtenus : 24 bits ÷1 = 36,3 ; 16 bits ÷1 = 24,2 ; 24 bits ÷2 = 18,2 ; 16 bits ÷2 = 12,1 ;
16 bits ÷4 = 6,1 Mo/s. La décimation applique un filtre demi-bande de 47 coefficients (Kaiser, plat jusqu'à 0,2·fe, > 60 dB
au-delà de 0,3·fe, vérifié par `tests/audio_convert_test.cpp`) ; ÷4 et ÷8 cascadent le filtre. Le retard du filtre est constant
(23 échantillons de la cadence d'entrée de chaque étage) et les premiers échantillons sont le transitoire du filtre. 16 bits = arrondi
au plus proche, sans dither (bruit de quantification -98 dBFS). La conversion se fait sur le thread d'écriture (~10 % d'un cœur), jamais
sur le thread d'acquisition. Les en-têtes WAV portent la bonne fréquence et le bon nombre de bits ; la colonne `first_frame` des
CSV compte les échantillons du fichier (position d'entrée ÷ décimation). Le choix est figé pendant un enregistrement.

**Vidéo** (colonne de réglages) : qualité H.264 (CRF 18 / 23 / 28 / 33, preset `veryfast`, bien plus compact que l'ancien `ultrafast`
pour une qualité égale mais plus de CPU : voir les images perdues dans la ligne d'état), taille de l'image (100 / 75 / 50 / 25 %) et cadence
(toutes les images, 1 sur 2 / 3 / 6). Mjpeg et ffv1 suivent la taille et la cadence ; le codec `raw` ignore la qualité et la taille.
Les choix sont mémorisés. `_video_info.txt` rappelle les réglages ; le CSV ne contient que les images enregistrées.

### Caméra acoustique (application C++)

Case « Acoustic camera » de la colonne de réglages (les micros doivent tourner) : formation de voies *delay-and-sum* dans le
domaine fréquentiel sur les 64 micros, carte de provenance du son superposée à l'image vidéo (non enregistrée dans le fichier).
Code : `src/AcousticCamera.h` (sans dépendance), test : `tests/acoustic_camera_test.cpp`.

- **Méthode** : ~1000 derniers échantillons continus des 64 voies (3 segments de 512, Hann, 50 %), FFT, pour chaque direction de la
  grille 48 × 27 (champ de la caméra) la somme `Σ X_m(f)·exp(-j2πf p_m·d/c)` sur la bande choisie, puissance en dB relative au maximum.
  ~8 ms par carte, 5 cartes par seconde par défaut. Si un paquet audio est perdu, seule la partie continue est analysée.
- **Géométrie** : positions des micros dans le repère caméra (x à droite, y en bas), caméra = trou Ø6 en (100, 100) mm :
  `x = y_kicad − 100`, `y = 100 − x_kicad` (le plan « côté port acoustique tourné de 90° à droite »). Hypothèse physique : si une
  source à droite de l'image apparaît à gauche (ou en haut/en bas), cocher « flip X » / « flip Y ». Un champ de 62,2° (IMX219)
  par défaut, réglable ; le champ vertical suit la forme de l'image.
- **Ce qu'on peut en attendre** : ouverture ~76 mm, donc largeur de faisceau ≈ λ/D : ~50° à 5 kHz, 13° à 20 kHz, 4° à 60 kHz. Il faut
  prendre la bande la plus haute que la source émet. Les micros sont espacés de 8 à 10 mm : au-delà de ~20 kHz apparaissent des
  faisceaux fantômes (repliement spatial), atténués par la disposition en spirale. Un son diffus donne une carte plate (contraste
  faible, pas de repère) ; le repère « az / él » n'apparaît que si le maximum ressort de plus de 3 dB de la médiane.
- **Vérifié hors matériel** sur des sources synthétiques (7 directions dont hors axe, 35 kHz, bruit ajouté, miroir) : le maximum tombe
  dans la bonne cellule (±1) et du bon côté. **Pas encore sur la carte réelle** : la correspondance canal ↔ micro, l'orientation de la
  caméra et la vitesse du son (343 m/s, 20 °C) sont des hypothèses à valider avec une source connue (haut-parleur sur une tonalité
  de 10 à 15 kHz placé à droite de l'axe de la caméra).

#### Baseline (bruit de l'environnement)

Bouton « Baseline » de la caméra acoustique : moyenne de 12 cartes (~2,5 s) de la puissance formée par direction, mesurée pendant
que seul le bruit habituel est présent (ventilateurs, ventilation, machine toujours en marche). Ensuite « subtract » affiche
ce qui **dépasse** la baseline : `puissance − k × baseline` (k = marge de +1 / +3 / +6 dB, défaut 3 dB), parties négatives
coupées. L'environnement seul donne une carte vide (« Nothing above the baseline ») ; une nouvelle source apparaît seule, même plus
faible qu'un bruit déjà présent (test : ventilateur à 6 dB au-dessus de la nouvelle source, la carte brute pointe le ventilateur,
la carte avec baseline pointe la nouvelle source, +15 dB au-dessus de l'environnement). Le repère affiche l'écart en dB sur la baseline.
La baseline n'est valable que pour les réglages de sa mesure (bande, champ, flips, forme de l'image) : en changer un la
supprime (message), il faut la refaire. Une marge plus haute réduit les fausses alarmes dues aux fluctuations du bruit (~±0,6 dB).
La baseline n'est pas mémorisée d'une session à l'autre.

### Aligner l'audio et la vidéo en post-traitement

`Software/Cxx/scripts/align_audio_video.py SESSION` (Python, stdlib seule) : reconstruit la table « n° de début de trame vidéo → instant »
à partir des CSV audio (chaque paquet porte le dernier début de trame vu), convertit `sof_count − latence` de chaque ligne de
`<session>_video.csv` en instant FPGA puis en position dans le WAV (`first_frame + (T − ts)/(528 × décimation)`), et écrit
`<session>_aligned.csv`. `--clap-frame K --clap-wav-seg S --clap-wav-sec T` calcule la latence à partir d'un clap visible et audible.
Auto-test sur données synthétiques (latence retrouvée, image abandonnée gérée par le saut de `sof_count`).

### Timecode commun audio / vidéo (application C++)

- **WAV** : chaque segment porte un chunk BWF `bext` (EBU 3285) dont `TimeReference` = nombre d'échantillons du fichier entre
  l'origine de l'horloge FPGA et son premier échantillon (`ts / (528 × décimation)`) ; l'audio commence donc à 714 octets (en-tête
  RF64 + `bext`). Lu par ffprobe (`time_reference`), DaVinci Resolve, Reaper, Pro Tools... comme un timecode de départ.
- **MP4** (H.264) : piste de timecode « tmcd » (`-timecode HH:MM:SS:FF`, 24 h cycliques) du **premier instant de la première image** sur la
  même horloge FPGA, plus une métadonnée `comment` (fréquence d'horloge, n° et ticks du début de trame, latence, cadence écrite). Un
  logiciel de montage cale audio et vidéo par timecode. MKV / AVI : métadonnée seulement.
- **Cadence réelle** : la cadence écrite dans le fichier est mesurée sur les débuts de trame du FPGA (par exemple 29,970 et non 30),
  sur les 8 premières images (≤ 0,4 s avant le début de l'encodage). Sans horloge audio (micros arrêtés) : cadence nominale, pas de timecode.
- **Images abandonnées** (file de l'encodeur pleine) : remplacées par une copie de la précédente (jusqu'à 5 de suite), colonne `dup` = 1 du
  CSV (le `sof_count` des copies continue) : la durée du fichier reste le temps réel. Les images perdues **avant** le recorder (PC qui ne lit
  pas toutes les images) ne sont pas vues du fichier : saut de `sof_count` dans le CSV.
- **Latence** : le timecode donne l'instant du début de trame de la première image moins `latence` périodes (réglage « Video delay » de
  l'application, à calibrer une fois avec un clap, voir `scripts/align_audio_video.py`). Par défaut 0 : le timecode est alors en retard de
  quelques images sur la réalité.
- **Précision** : la fréquence annoncée par le WAV est 189 318 Hz (entier) pour 189 318,18 réels : le timecode du WAV dérive de 0,95 ppm
  (3,4 ms par heure) par rapport à l'horloge FPGA que suit le timecode vidéo.

#### Champ de vision acoustique et mode « wide field »

Le réseau est **plan** (64 micros omnidirectionnels, ouverture de 78 mm, espacement moyen au plus proche voisin 8,5 mm) : il peut pointer sur tout l'hémisphère
avant, bien au-delà du champ de la caméra (IMX219 : 62,2° en horizontal ; 37,6° en vertical dans le mode 16:9 de l'application). Le mode
« wide field » (case + limite ±45 / ±60 / ±75°) étend la carte autour de l'image : l'image est dessinée en petit au centre avec son cadre et un
graticule en degrés. Calcul : 92 × 52 directions à ±60° (~35 ms par carte au lieu de ~8 ms, soit ~17 % d'un cœur à 5 cartes/s).

Réponse spatiale du réseau (`tests/array_response.cpp`, onde plane, sans bruit, source à 0° ou hors axe en azimut) :

| f | largeur à −3 dB à 0° | à 30° | à 60° | lobe secondaire / fantôme le plus fort dans l'hémisphère |
|---|---|---|---|---|
| 5 kHz | 53° | 68° | 65° | aucun |
| 10 kHz | 26° | 30° | 50° | −16 à −22 dB |
| 20 kHz | 12° | 14° | 29° | −11 à −16 dB |
| 40 kHz | 6° | 7° | 13° | −9 dB (repliement spatial) |

- Hors axe, le lobe s'élargit en azimut à peu près comme 1/cos θ (ouverture apparente réduite) ; il reste de la même largeur en élévation.
- Un réseau plan ne distingue pas l'avant de l'arrière (la réponse ne dépend que des composantes dans le plan de la carte) : on suppose que le PCB et
  le boîtier arrêtent les sons venant de derrière (micros à port arrière, caméra et ports du même côté). Non vérifié.
- Au-delà du champ caméra, les lobes fantômes de la bande haute deviennent visibles (−9 dB à 40 kHz) : ils sont invisibles dans l'image seule.
  À haute fréquence, un maximum loin de l'axe est plus incertain : le confirmer dans une bande plus basse.
- Les directions rasantes (> 75°) sont très élargies et sensibles à tout le reste (réflexions sur la carte, câbles) : la limite du mode est ±75°.

### Enregistrement FLAC (application C++, liste « WAV / FLAC » de la fenêtre Microphones)

FLAC est sans perte et ne dépasse pas 8 canaux par flux : un segment de 60 s devient **8 fichiers de 8 canaux**
(`<session>_000_ch01-08.flac` … `_ch57-64.flac`, le fichier k contient les micros 8k+1 à 8k+8 dans l'ordre), chacun produit par un processus
`ffmpeg` (encodeur FLAC natif, niveau 5) qui reçoit ses 8 voies sur un tube (`src/AudioFlac.h`). Le CSV du segment est le même que pour le WAV
(`first_frame` = indice d'échantillon dans chacun des 8 fichiers) ; la décimation et le passage à 16 bits se combinent avec FLAC.
- **Place et réglages** : comparaison sur le modèle de chaîne PDM du dépôt (8 voies, scène calme, 24 bits, 2 s ; ce n'est pas un vrai micro) :

  | Encodeur | Taille / PCM | CPU pour 64 voies (1 cœur = 100 %) |
  |---|---|---|
  | ffmpeg FLAC niveau 5 (défaut ffmpeg) | 69,8 % | 55 % |
  | ffmpeg FLAC niveau 8 | 67,3 % | 88 % |
  | **ffmpeg FLAC niveau 5 + prédicteur d'ordre 32 (levinson, 1 passe) = défaut de l'appli** | **60,1 %** | 75 % |
  | ffmpeg FLAC niveau 11 / 12 | 60,1 % | 210 % / 450 % |
  | FLAC de référence `flac -8 -l 32 -b 8192` | 60,3 % | 200 % |
  | WavPack (CLI) défaut / `-hh` / `-hhx6` | 70,4 % / 70,1 % / 69,9 % | 50 % / 70 % / 30 cœurs |
  | WavPack 64 voies en un seul fichier | 70,2 % | 70 % |

  L'ordre de prédiction 32 est ce qui compte : la bande au-dessus de ~80 kHz est presque vide (filtre de décimation), un long prédicteur en profite, pas WavPack
  (décorrélateur plus court). Les fichiers sont lus par ffmpeg et par le décodeur de référence `flac -t` (l'ordre 32 sort du sous-ensemble « subset » du format :
  tous les décodeurs libFLAC/ffmpeg l'acceptent, peut-être pas un lecteur matériel très ancien). Avec de vrais micros les chiffres seront autres (bruit
  de fond, surtout en ultrasons) : enregistrer une fois en WAV et une fois en FLAC dans les mêmes conditions et comparer les tailles. Les niveaux 0 à 4 de
  ffmpeg donnent 63 à 70 %, sans intérêt ; WavPack ne gagne que s'il faut un seul fichier de 64 voies.
- **CPU** : ~75 % d'un cœur pour les 8 fichiers sur un Xeon 2,1 GHz (la mesure fluctue de ± 20 %).
- **Vérifié** : aller-retour sans perte bit à bit avec un vrai ffmpeg, enregistrement complet par `AudioCapture` en 24 et 16 bits (3 segments, 24 fichiers,
  pas de WAV), refus clair si ffmpeg ou son encodeur FLAC manque.
- **Pas de TimeReference BWF** dans FLAC : les éditeurs ne lisent pas de timecode des FLAC. Les fichiers portent des commentaires Vorbis
  (`time_reference`, `fpga_tick_hz`, micros contenus) ; l'alignement audio/vidéo passe par le CSV (`scripts/align_audio_video.py` lit la fréquence d'un
  WAV ou d'un FLAC).
- Un lecteur affichera 7.1 (FL, FR, FC...) : c'est l'étiquette de canal que FLAC impose à 8 voies, sans rapport avec les micros.

#### Fichiers FLAC « plats » ou vides : cause trouvée et corrigée (audit du 27/11)

Constat : avec les réglages précédents (ffmpeg libre de choisir la taille de bloc), des fichiers FLAC enregistrés par l'application étaient lus
**sans aucun son** (fichier vide, ou silence) par ffmpeg et les logiciels qui s'en servent, alors que libFLAC (`flac -t`, `flac -d`) les lisait
parfaitement et bit à bit. Cause : à ces fréquences d'échantillonnage ffmpeg choisit des blocs de **16 384 échantillons** ; pour 8 voies de 24 bits une trame fait alors
jusqu'à ~270 Ko et **le lecteur FLAC de ffmpeg ne rend rien pour de tels fichiers** (0 trame sur 378 636 dans le cas mesuré ; 12 288 échantillons passent, 16 384 et 32 768
non). Les groupes de voies bruyants (trames les plus grosses) étaient touchés, les groupes calmes ou morts non : d'où « certains fichiers ». L'ancien test
n'attrapait pas le défaut car son signal compressait assez pour rester sous le seuil. Correctif : `-frame_size 4096` (défaut libFLAC, trames < 100 Ko, +0,2 % de taille), et un test sur
du bruit pleine échelle (le pire cas) relu par ffmpeg.

- `scripts/check_flac.py DOSSIER` liste les FLAC que ffmpeg ne sait pas lire ; `--fix` les réencode en place (décodage libFLAC puis ffmpeg avec `-frame_size 4096`, original
  conservé en `.orig.flac`, métadonnées reprises). Nécessite ffmpeg et le programme `flac`.
- Audit de tout le flux (`tests/audio_record_audit.cpp`) : paquets → AudioCapture → WAV ou 8 FLAC, 24 / 16 bits, décimation ÷2, paquets perdus, 5 segments
  de 0,6 s ; **toutes les voies de tous les segments** sont relues et comparées bit à bit au signal injecté (24 bits ; 16 bits à ±128), aucune voie plate. Le flux d'enregistrement
  lui-même (découpage en blocs, segments, conversion, répartition des 64 voies sur 8 fichiers) est donc correct ; si un fichier lisible est réellement plat, la cause est en amont
  (matériel ou configuration, voir ci-dessous).
- Si un fichier se lit bien mais ne contient qu'un signal plat : (1) la voie était-elle plate dans l'affichage en direct (fenêtre Microphones) ? Si oui, la source est le matériel :
  un groupe de 16 voies (2 fichiers FLAC) correspond à un tampon d'horloge `Clock_n` (voir `mic_map.md`), un fichier de 8 voies à 4 lignes PDM ; les lignes 5 à 32 sont sur les banques 86/87
  alimentées par VIO3 (à régler à 1,8 V). (2) En 16 bits, un signal très faible (bruit de quelques dizaines de pas 24 bits) se réduit à 0 / ±1 : essayer 24 bits.

### Encodeurs en tâche de fond et fenêtre « Encoders » (application C++)

- **Plus de fenêtres de terminal** : `popen()` passait par `cmd.exe`, d'où une console par ffmpeg (8 à chaque segment FLAC, plus la vidéo). Les encodeurs sont maintenant lancés par
  `ChildProcess` (`src/FfmpegUtil.h`) : sans shell, **sans fenêtre** (`CreateProcess` + `CREATE_NO_WINDOW` sous Windows, `posix_spawn` ailleurs), en **priorité inférieure à la normale**,
  stdin = tube, stdout ignoré, stderr dans un fichier `…_ffmpeg.log` (supprimé s'il est vide). Les arguments sont passés tels quels (plus de problème de guillemets ni de `;`).
  Le sondage de ffmpeg au démarrage (`ffmpeg -encoders`) est silencieux aussi. Testé : lancement, tube de 3 Mo, codes de sortie, enfant absent ou mort (pas de SIGPIPE), absence de
  fuite de descripteurs entre enfants (`tests/child_process_test.cpp`). Le code Windows compile (mingw) mais **n'a pas été exécuté**.
- **Démarrage hors du thread d'acquisition** : les 8 processus d'un segment FLAC sont créés par le thread d'écriture (quelques centaines de ms, davantage avec un antivirus) ; l'acquisition
  continue de remplir la file entre-temps (limite FLAC portée à 256 Mio ≈ 7 s d'audio). Avant, ce démarrage bloquait le thread d'acquisition et perdait des paquets à chaque segment.
- **Fenêtre « Encoders... »** (boutons dans la colonne de réglages et dans la fenêtre Microphones) : file d'attente audio en Mo, en secondes d'audio et en % de la limite (avertissement au-delà de 50 %),
  et une ligne par encodeur FLAC (8 par segment, plus ceux du segment précédent qui finissent) : état (starting / running / finishing / done / error), PCM reçu, taille du fichier, rapport
  taille/PCM, **CPU** de chaque processus (Windows et Linux) et **« Writer waiting »** = part du temps pendant laquelle l'enregistreur a dû attendre cet encodeur parce que son tube était plein
  (~100 % partout : les encodeurs ne suivent pas) ; pour la vidéo : images écrites / abandonnées / copies et remplissage de la file.
