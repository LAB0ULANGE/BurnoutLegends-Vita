# Journal de performance — Burnout Legends Vita, objectif 60 fps

Méthode : `BRIEF_PERF_60FPS.md` (F:\Burnout Legends). Une hypothèse = un
changement = un commit, mesuré sur la vraie Vita (même scène, même durée).
Gain < 0,3 ms ou régression visuelle : commit annulé.

## Étape 0 — Instrumentation (2026-11-12)

Module `profiles/burnout/host/perf_counters.{hpp,cpp}`, compilé seulement
avec `-DBURNOUT_PERF_COUNTERS=ON` (CMake ; `PERF_COUNTERS` sur les sources
hôte, le code généré n'est pas recompilé). Désactivé : les sites
`PERF_ONLY(...)` ne produisent aucun code.

Toutes les 600 images, une ligne par compteur dans `ux0:data/burnout-perf.log`
(PC : `burnout_perf.log`) : moyenne, maximum, 1 % pire (99e centile = 6e plus
grande valeur sur 600).

| Compteur | Thread (cœur Vita) | Mesure |
|---|---|---|
| `t_cpu_game` | émulation (0) | d'un sceDisplaySetFrameBuf au suivant, moins le temps bloqué (attente du moteur GE, du mixeur SAS, cadencement temps réel) : code recompilé + HLE |
| `t_audio` | où le mixage SAS a lieu | mixage SAS de l'image (la ligne précise « SAS worker, other core » quand il tourne sur l'autre cœur) |
| `t_ge_translate` | décodage (1) | listes GE parcourues et traduites en opérations GL (décodage + enregistrement), par image présentée |
| `t_gl_submit` | GL (2) | rejeu de l'image (appels vitaGL), moins la présentation |
| `t_swap` | GL (2) | présentation : dernier quad, vglSwapBuffers et son attente GPU / vsync |
| `draws`, `state_changes` | GL (2) | appels de dessin ; opérations d'état GL rejouées (enable/disable, blend, profondeur, stencil, masques, scissor, viewport, programme, framebuffer, textures liées et paramètres, uniformes) |
| `vertices`, `tex_uploads` | décodage (1) | sommets convertis ; envois de textures enregistrés |

Version Vita de mesure : `0.0.82-perf` (bulle habituelle BRNG00001).
Réglages de référence : 960×544 fixe par défaut, 480×272 fixe en tenant L
au lancement ; résolution dynamique coupée dans les deux cas (noté en tête
du journal).

Vérifié sur PC (course scriptée, 4 fenêtres de 600 images) : les lignes
s'écrivent, valeurs cohérentes. `t_audio` = 0 sur PC en mode scripté (son
coupé), à vérifier sur Vita.

Base de mesure : le traducteur **sans** l'intégration LWL/LWR/SWL/SWR
(commit 864d48f, fait avant ce brief, gain non mesuré) : retirée du corpus
Vita pour la base, elle sera la première hypothèse mesurée.

## Scène de référence

À fixer avec l'utilisateur : Road Rage sur Waterfront (proposée, la plus
lourde selon lui), même voiture, 60 s depuis le départ, trafic présent ;
plus une séquence de crash/takedown. Chaque scène en 960×544 puis 480×272.

## Étape 1 — Diagnostic

### Limiteur à 30 ?
Oui, dans le jeu lui-même (établi le 2026-11-12, commit 49e30fc) : le
gestionnaire de vblank 0x08855374 force 2 vblanks par image en course
(0x088553F4, tant que l'octet 0x08DCC999 vaut 0). Les menus demandent 30
(0x088360A4 a1 = 1). Retiré sur PC par l'option `fps60` (1 vblank par image
quand le pas vaut 16 ms) ; pas encore essayé sur Vita. Frame réelle une fois
le limiteur retiré sur Vita : **non mesurée**.

### Logique liée au framerate ?
Non au sens « vitesse doublée » : le jeu avance par pas de 1/60 s
(0x08A4A144 : 1/rate s à 0x08ED6AFC, 1000/rate ms à 0x08ED6B00 ; la course
règle rate = 60) et fait N pas par image (+0x32FAC de l'objet jeu, 2 en
course à 30). Mesuré sur PC : 600 pas pour 600 vblanks à 30 comme à 60
(fps60 : N = vblanks écoulés depuis l'image précédente, 0x0880F48C).
Validé en jeu par l'utilisateur sur PC (même vitesse).

### Mesures (2026-11-12, Vita, versions 0.0.82-perf et 0.0.82-perf480)

Scène : Road Rage, circuit US C1 (`Tracks/US/C1_V1`, le même dans les trois
passages), même voiture, crashs et takedowns ; fenêtres de 600 images prises
en course seulement (fenêtres 4-7, 2-5 et 3-7 des trois journaux). Moyenne des
moyennes de fenêtre ; « pire » = plus grand 1 % pire des fenêtres.
Journaux : `original/vita_logs/burnout-perf_0.0.82.log` (deux passages
960), `burnout-perf_480.log`, et `burnout-0.0.82-perf*.log` (image complète).

| Compteur | 960×544 passage 1 | 960×544 passage 2 | 480×272 |
|---|---|---|---|
| image complète (moy. des moyennes sur 300 images) | 37,1 ms | 37,9 ms | 35,4 ms |
| `t_cpu_game` (cœur 0) | 31,4 (pire 48,0) | 33,6 (51,4) | 33,6 (50,5) |
| `t_ge_translate` (cœur 1) | 25,9 (38,9) | 30,5 (45,3) | 29,6 (44,3) |
| `t_gl_submit` (cœur 2) | 18,3 (48,0) | 21,8 (58,9) | 20,1 (67,2) |
| `t_swap` (cœur 2, attente GPU / vsync) | 10,7 (30,5) | 9,6 (29,0) | **0,7** (16,0) |
| `t_audio` (SAS, autre cœur) | 3,3 (7,5) | 3,6 (8,5) | 2,9 (7,1) |
| `draws` | 347 (595) | 398 (605) | 443 (704) |
| `state_changes` | 1 179 (1 933) | 1 534 (2 202) | 1 655 (2 170) |
| `vertices` | 33 646 (60 433) | 38 172 (61 799) | 37 320 (66 328) |
| `tex_uploads` | ~0 | ~0 | ~0 |

Le passage 480 a plus de dessins (scène plus chargée : autre partie, autres
crashs), pas un effet de la résolution.

### Répartition du budget (960×544, budget 60 fps = 16,6 ms par cœur)
Les trois cœurs travaillent en chaîne ; l'image dure autant que le plus lent.
- Cœur 0, jeu recompilé + HLE : ~32 ms (**2× le budget**).
- Cœur 1, traduction GE → opérations GL : ~28 ms (**1,7×**).
- Cœur 2, appels vitaGL ~20 ms + présentation/attente GPU ~10 ms (**1,8×**).
- Son : ~3,5 ms sur le cœur du mixeur SAS.
- Aucun compteur n'est près du budget : un 60 fps demande de diviser par ~2
  les trois cœurs, pas un seul.

### 960×544 contre 480×272
4× moins de pixels : l'image passe de ~37,5 à 35,4 ms (≈ -2 ms, -6 %).
`t_swap` tombe de ~10 à 0,7 ms ; les cœurs 0 et 1 ne bougent pas
(`t_cpu_game` et `t_ge_translate` égaux, à l'écart entre passages près).
**Blocage CPU.** Le GPU coûte ~10 ms d'attente en 960 mais sur le cœur 2
seulement, qui n'est pas le plus lent : les pistes GPU (overdraw, shaders,
effets plein écran) ne rapporteraient presque rien sur l'image tant que les
cœurs 0 et 1 restent à ~30 ms. Laissées de côté.

## Étape 2 — Liste proposée (en attente de validation)

Classée par gain estimé ; estimations, pas des mesures.

| # | Cœur | Optimisation | Gain estimé | Confiance |
|---|---|---|---|---|
| 1 | 1 | Conversion des sommets (33 000-62 000 par image) : plus de géométrie statique réutilisée, le reste en NEON | 3-8 ms (cœur 1) | moyenne, après découpage des 28 ms du cœur 1 |
| 2 | 1 | Listes d'affichage identiques d'une image à l'autre : ne pas les réinterpréter (idée PPSSPP, à étudier) | 2-6 ms (cœur 1) | faible à moyenne |
| 3 | 2 | Changements d'état GL inutiles (1 200-1 800 par image pour ~400 dessins) | 1-4 ms (cœur 2) | moyenne ; recensement par type codé (`perf_state_census`, version PERF), pas encore mesuré |
| 4 | 0 | Traducteur : LWL/LWR/SWL/SWR intégrés (commit 864d48f) | 0,1-0,5 ms | bonne, risque < seuil |
| 5 | 0 | Fonctions du jeu les plus chères réécrites (collision 0x08A3C868 en tête, ~1,4 ms) | 0,5-1 ms chacune | moyenne |

Même si les cinq réussissent, le cœur 0 resterait vers 30 ms : 30 fps plus
stable, pas 60.

### Refonte à valider avant de commencer (> 1 journée) : registres invités dans les registres hôte

Constat (code ARM produit par GCC pour l'unité 0142, `restrict/u_*.s` du
2026-11-12) : chaque écriture d'un registre PSP (gpr, fpr, vfpu) devient un
stockage dans `AllegrexContext` en mémoire, chaque lecture en début de bloc un
chargement. Les accès mémoire invités 32 bits n'empêchent déjà plus GCC de
garder les valeurs (types distincts, `GuestWord`), mais les accès octet/demi-
mot (char), les appels sortants et la fin de chaque unité imposent tout de
même de ranger le contexte, et les valeurs vivantes d'un bloc à l'autre
repassent par la mémoire.

Idée : dans chaque fonction d'unité, des variables locales pour les registres
invités utilisés, chargées à l'entrée et rangées seulement aux sorties de
l'unité, autour des appels (chaînage, HLE, rt.*) et aux points où le runtime
lit le contexte. GCC peut alors les placer en registres ARM et supprimer les
allers-retours mémoire dans les boucles chaudes.

Risques : correction (chaque point où le runtime ou un autre bloc lit le
contexte doit voir les valeurs rangées) ; coût des chargements/rangements aux
entrées/sorties pour les fonctions courtes très appelées (peut annuler le gain) ;
temps de compilation (unités plus lourdes pour GCC). Vérification : empreinte
mémoire du banc PC identique au bit près, puis banc Vita (`burnout-bench`,
déterministe) pour le temps du cœur 0.

Gain : inconnu tant qu'un prototype n'est pas mesuré. C'est le seul candidat
identifié à ce jour pour viser une division du cœur 0 par ~2 ; rien ne
garantit qu'il y parvienne.

Mesures PC : le code généré est compilé sans intégration (`/Ob0`) sur PC, ses
temps ne représentent pas la Vita ; le PC sert à l'exactitude, la vitesse se
mesure sur Vita.

## Recherche du 2026-11-12 au soir (sources et journaux)

- **Cœur 1, phases échantillonnées** (journaux 0.0.82-perf, en course, % des
  échantillons du cœur 1) : 10 boucle des listes (y compris PRIM rapides et
  matrices) ~21 % ; 11 fin d'image ~12 % ; 6 enregistrement des dessins
  ~12 % ; 14 commandes d'état ~11 % ; 3 lecture des sommets ~9 % ; 4-5 index
  ~9 % ; 7-9 textures, uniformes, envoi des sommets ~16 %. La boucle est déjà
  optimisée (état répété sauté sans appel, chemins rapides matrices et PRIM).
  La conversion des sommets n'est pas le premier poste : la liste est revue.
- **vitaGL** (`tools/src/vitaGL`, README) : notre build a `NO_DEBUG`
  (`SKIP_ERROR_HANDLING`) mais aucun speedhack. `DRAW_SPEEDHACK` saute
  surtout des vérifications par attribut quand les sommets ne sont pas dans
  un VBO ; nos dessins passent déjà par des VBO (géométrie statique en
  tampons GPU, le reste copié une fois en mémoire scratch + `vglBufferData`,
  `ge_gl.cpp` ~4360). Gain attendu < 0,5 ms : écarté.
- **PortableKit** (github.com/TeamGDB/PortableKit, MIT, frère de PSPRecomp,
  `tools/codegen_main.cpp` ~1720, `docs/ARCHITECTURE.md`) : ils ont eu un
  cache de registres invités (par bloc et entre unités, « hot-register ») et
  l'ont retiré : dans des fonctions générées de ~10 000 lignes, MSVC ne
  convergeait plus (unités > 2 Go, mémoire saturée). Notre note du
  2026-10-30 (mémoire du projet) : « registres en variables locales = perte
  tant qu'un accès mémoire fait un appel » ; ce n'est plus le cas chez nous
  (table de pages). Risque principal de la refonte : la compilation.
- **Point oublié dans le budget** : en course à 30, le cœur 0 fait 2 pas de
  simulation par image ; à 60 il n'en ferait qu'un. Les ~32 ms ne sont donc
  pas le coût d'une image à 60. Mesure prévue : version PERF avec
  `ux0:data/burnout/fps60.txt` (limiteur coupé) et
  `ux0:data/burnout/single_step.txt` (un pas par image même si l'image est
  lente : la course ralentit, mais `t_cpu_game` donne le coût d'une image à 60).

## Nuit du 2026-11-12 au 13

- **Recensement des états GL (piste 3)**, PC, course scriptée (les comptes
  ne dépendent pas de la machine), par image : enable/disable ~59 (4
  inutiles), blend ~20 (1), profondeur ~16 (1), stencil ~34 (3), scissor/
  viewport ~8 (6), programmes ~75 (0), textures liées ~245 (0), uniformes
  vec4 ~200, **matrices ~1 030**. Moins de 20 changements inutiles par image :
  **piste 3 abandonnée** (gain < 0,3 ms). Les matrices (2-3 par dessin) sont
  déjà gardées par slot et envoyées au dessin si changées ; leur coût réel
  dans vitaGL reste à mesurer (piste possible pour le cœur 2).
- **Bancs Vita A/B prêts** pour la piste 4 (LWL/LWR/SWL/SWR intégrés) :
  `out/vita_opt/burnout-bench-A-base.vpk` (rapport `ux0:data/burnout-bench.txt`)
  et `burnout-bench-B-lwl.vpk` (`burnout-bench-B.txt`). Même course
  scriptée, même bulle (BRNB00001) : installer A, lancer, puis B, lancer.
  **Correction 2026-11-13** : le fichier A était une copie de B, au bit près
  (même md5, écrit `burnout-bench-B.txt`), et tous les corpus actuels ont déjà
  LWL/SWL intégrés (28 sites, unités 0021 et 0142) : la piste 4 seule n'est
  pas mesurée. B sert de référence pour C (C = B + registres en locales).
  A renommé `NE-PAS-UTILISER_bench-A-est-une-copie-de-B.vpk`.
- **0.0.83-perf** (compteurs + `fps60.txt` / `single_step.txt`) et **0.0.83**
  (jeu normal) : couleurs 4-8 dans les palettes, traducteur LWL/SWL intégré.

### Refonte du traducteur, première expérience (registres GPR en variables locales)

`profiles/burnout/tools/lower_gpr_locals.py` (expérimental, post-passe sur un
corpus Vita) : dans la fonction d'entrée de chaque unité, les registres
invités 1-31 deviennent des variables locales ; elles sont rangées dans le
contexte avant chaque `return` et avant chaque appel qui reçoit le contexte
(chaînage d'unités, fonctions natives), et relues après. FPR et VFPU non
touchés.
- Compilation GCC de l'unité 0142 : 27 s avec ou sans (pas d'explosion,
  contrairement à PortableKit sous MSVC).
- Statique (unité 0142) : plus d'accès mémoire au total (rangement de 31
  registres à chaque sortie/appel) ; la boucle chaude ne se compare pas de
  façon fiable (blocs réordonnés). Seule une mesure Vita tranche.
- Corpus complet transformé (`out/gen_regs`, 167 unités, aucun motif non
  traité) ; banc **C** : `burnout-bench-C-regs.vpk`, rapport
  `burnout-bench-C.txt`. Exactitude : empreinte RAM du rapport C = celle de A.
- **Exactitude vérifiée sur PC** (corpus PC transformé de même,
  `out/gen_pc_regs`, build `out/burnout-regs`, banc
  `race_world_tour_compact`) : empreinte RAM `3c94cc5c24524146`, identique à
  la référence. Deux erreurs trouvées ainsi avant la Vita : les `return`
  n'étaient pas rangés (caractère de contrôle à la place de `\b` dans le
  script), et `AllegrexContext::execute_signed_add` (ADD/ADDI avec trap, 24
  sites) lit et écrit `ctx.gpr` lui-même (fait sur les locales). Compilation
  MSVC du corpus transformé : 6 min, pas d'explosion. Code Vita du banc C :
  segment de code +23 % (rangements aux sorties et appels).

### État au matin du 2026-11-13

- Banc **C corrigé** : compilation Vita arrêtée par le système (mémoire basse)
  à 96/177 unités dans `out/vita-regs` ; les objets compilés sont gardés,
  reprendre avec `cmake --build out/vita-regs -j 2 --target
  burnout-bench.vpk-vpk` (avec la ligne temporaire `BURNOUT_BENCH_SUFFIX "-C"`
  en tête du bloc du banc dans `main_vita.cpp`). L'ancien C (faux) est renommé
  `NE-PAS-UTILISER_...`.
- Variante **D** (GPR + FPR en locales, option `--fpr`) : corpus transformés
  (`out/gen_regs2`, `out/gen_pc_regs2`), pas encore compilés ni vérifiés.

### Mesure à 60 (0.0.83-perf, fps60 + single_step) et bancs de contention, 2026-11-13

- 0.0.83-perf, Road Rage US C1, **un seul pas de 1/60 s par image** :
  `t_cpu_game` 30-36 ms (fenêtres de course), comme à 30 avec deux pas.
  Le coût du cœur 0 est **par image dessinée**, pas par pas de simulation.
- Le banc sans affichage (même code de jeu) fait une image (2 pas) en
  **9,17 ms**. Écart ×3-4 avec le jeu affiché.
- Banc S (B + charge sur les cœurs 1-2, `ux0:data/burnout/stress.txt`),
  même course, même empreinte `0b86387cdb031e18` :

| Charge sur les cœurs 1-2 | ms/image (flip moy.) | p99 |
|---|---|---|
| aucune (banc B) | 9,17 | 9,30 |
| `cpu` (calcul en registres) | 9,11 | 9,17 |
| `mem` (copies de 4 Mio en boucle) | **15,28** | 15,46 |

  → seul le trafic mémoire des autres cœurs ralentit le cœur 0 (+67 % au
  pire cas). Cela n'explique pas tout l'écart (15 contre ~30 ms) : reste du
  travail propre au jeu affiché sur le cœur 0 (prépasse 2,7 + copie des
  listes 2,4 + attente du front GE 2-4 + interruptions 6,4 ms par image dans
  le journal) et la scène (Road Rage contre la course du banc).
- **Même course que le banc, avec affichage** (0.0.83-perfb, World Tour
  Compact 1re épreuve, conduite manuelle, 30 i/s, 960x544) : charge du cœur 0
  64-70 % de 33,3 ms → **~21-23 ms occupés par image**, contre **9,17 ms**
  sans affichage (banc B). Détail par image : user_main 16-25 ms, interruptions
  3,3, prépasse des listes 0,7, copie des listes (350 Kio) 2,0, attente du
  front GE 0,2-2,4. Le jeu tient 30 sur cette course (cœurs à ~70 %).
- **Correction de l'instrument** : `t_cpu_game` = intervalle entre flips moins
  les attentes repérées ; l'attente de la vblank suivante quand le jeu est en
  avance n'est pas retirée. Il surestime donc le travail quand il reste de la
  marge (Compact : 26-28 affiché pour ~22 occupé). La charge par cœur
  (`core load`) est la mesure fiable. Road Rage : 77-92 % → 26-31 ms occupés.
- **Piste 1 (copie des listes hors du cœur 0), recensement Vita**
  (0.0.83-perfc, Compact) : en course, **100 % des listes** sont réécrites
  par le jeu pendant leur marche, 20-37 Kio sur ~345 Kio, répartis sur des
  dizaines de pages différentes des deux tampons (0x08400000 et 0x08500000,
  1 Mio chacun, en alternance). Pas de petite zone fixe à copier seule : la
  copie complète reste nécessaire. Gain possible restant (copie partagée
  entre deux cœurs) < 1 ms : **piste 1 abandonnée** sous cette forme.
- **Temps des imports sur le cœur 0** (0.0.83-perfd, Compact, par image) :
  sceDisplayWaitVblankCB 8,5-11,9 ms (**attente** : marge à 30 i/s, pas du
  travail) ; **sceGeListEnQueue 2,8-3,4 ms, entièrement dans l'interruption
  vblank** (le gestionnaire 0x08A37B94 met la liste en file : attente du
  front + prépasse 0,7 + copie 2,0) ; sceAudioOutputPannedBlocking 1,2-2,2
  (attente du son) ; sceIoReadAsync 0,5-1,2 ; sceAtracDecodeData 0,3-1,0 ;
  __sceSasCore 0,4. L'« anomalie » de l'interruption = la mise en file des
  listes, déjà connue. La copie (2,0 ms pour ~350 Kio) est ~4× plus lente
  que la même copie mesurée à froid (0,46-0,64 ms pour 400 Kio).
- **Mesure Vita de la copie partagée** (0.0.83-perfe, Compact, fenêtres de
  course alternées, 4 de chaque) : copie 1,87 → **1,25 ms/image** ;
  sceGeListEnQueue 2,86 → **2,25 ms** (hors 1re fenêtre) ; charge du cœur 0
  67,8 % → 60,8 % (bruitée, scène différente d'une fenêtre à l'autre).
  **Gain retenu ~0,6 ms** (> 0,3) : copie partagée **activée par défaut**.
- Bilan Compact : ~22 ms occupés = imports ~5 ms + code du jeu ~17 ms (9 ms
  sans affichage). Le surcoût du code du jeu (~8 ms) ne vient pas d'un
  travail en plus (PC : 5,5 contre 5,7 ms, même course) : **contention
  mémoire** (cœurs 1-2 et GPU).
- **Copie des listes partagée entre cœur 0 et cœur 2** (`ge_front_copy_split`,
  chaque cœur copie une moitié ; le front est inactif à ce moment-là) :
  exactitude PC vérifiée (course Compact rendue, `--async-ge`, empreinte
  `7aa828f82c773ab5` identique, 4 captures identiques à l'octet). Version
  Vita **0.0.83-perfe** : alterne coupée/active à chaque rapport (300 images),
  le journal donne « copy X ms/flip (split on|off) ». À mesurer.
- **Dessin coupé une fenêtre sur deux** (0.0.83-perff, Compact, 12 paires de
  fenêtres de course) : `user_main` **17,97 ms avec dessin, 17,54 sans** ;
  le GPU et le fil GL ne ralentissent pas le code du jeu (hypothèse
  « contention par le GPU » écartée). Par contre, avec dessin, **le cœur 2
  est à 98-99 %** (fil GL + front GE + son) et l'émulation attend le front GE
  11-15 ms par image (sans dessin : 0,4-0,8 ms, cœur 2 ~60 %).
- **Biais du banc** : le banc sans affichage tourne **sans son** (SAS refusé,
  le jeu ne gère alors pas ses voix) ; la comparaison 9,17 contre ~22 ms
  inclut donc le travail du son. À mesurer sur PC (son on/off).
- **Son, mesure PC** (course Compact rendue, `--sound-dump` + musique) :
  `user_main` 5,8-6,0 ms avec son, 6,0-6,1 sans. Le son ne pèse pas sur le
  code du jeu ; le biais du banc est négligeable.
- État : code du jeu sur le cœur 0 ~18 ms (Vita, affichage) contre ~9 ms
  (banc) ; ni le GPU (perff), ni le son (PC), ni un travail en plus (PC) ne
  l'expliquent. Reste : trafic mémoire/cache du cœur 1 (décodage des listes,
  lit ce que le cœur 0 vient d'écrire) et du cœur 2. Pour 60 i/s il faut en
  plus diviser par ~2 la charge du cœur 2 (98-99 % avec dessin, à 30 i/s).
- **Chemin de dessin du fil GL (cœur 2)**, 0.0.83-perfg, Compact, par image :
  hachage de la géométrie statique **7,2-8,1 ms pour ~550 Kio** (~70 Mo/s,
  attente mémoire ligne par ligne), copie vers la mémoire GPU 1,7-2,0 ms
  (~185 Kio), expansion des indices 0,5-0,7, uniformes 1,2-1,9, appels
  vitaGL (dessins et états) 7,4-8,7 ms ; fil GL occupé 33-35 ms ; cœur 2
  98-99 %.
- **Préchargement dans le hachage** (`__builtin_prefetch` 256 o d'avance,
  même résultat) : 0.0.83-perfh, hachage **2,4-2,9 ms** (−5 ms), fil GL
  occupé 22-27 ms, cœur 2 79-85 %, attente du front GE par l'émulation
  11-15 → 0,2-0,4 ms. **Gardé.** (Le recensement des réécritures de perfc
  tournait encore sur le cœur 2 dans perfd-perfg : coupé, `ge_front` 32 % →
  14 % ; ce n'est pas un gain du jeu, un biais de mesure en moins.)
- **Détail du fil GL et de vitaGL** (0.0.83-perfj, Compact ; chiffres gonflés
  par l'instrumentation) : glDrawElements de vitaGL **17-19 µs par dessin**
  (~380/image) : programme de fragments 1,3-1,6, textures 1,4-1,7, attributs
  1,5-1,6, programme de sommets 2,4-2,7, uniformes 2,2-2,4, flux 1,1-1,2,
  **reste (surtout sceGxmDraw) 7-8,4**. sceGxmDraw émet tout l'état en
  attente : incompressible. Contourner vitaGL ne rendrait que ~2 ms/image
  (et non la majeure partie) : à revoir avant d'y investir des jours. Op GL
  par image : Draw 21-23 ms, BindTexture 1,9-2,2 (~220), UniformMatrix 1,2
  (~650), Present 1-1,4, UseProgram 0,7, Uniform4 0,45.
- **Biais d'instrumentation** : le recensement des états GL (une table par
  op, ~1 700 op/image) et les chronos tournaient dans toutes les versions
  PERF ; désormais seulement avec `ux0:data/burnout/gl_detail.txt`.
  0.0.83-perfk = mesure propre du fil GL (sans ces outils).
- **Mesure propre** (0.0.83-perfk, Compact, sans outils de détail) : fil GL
  occupé **19,7-24,3 ms/image** (upload 7,7-8,8, dessins/états 5,7-7,6,
  autres 4,0-4,9, présentation 1,4-4,0) ; cœur 2 **69-75 %** ; cœur 1
  75-81 % ; **cœur 0 69-85 %** (`user_main` 17-24 ms) : le cœur 0 redevient
  le plus chargé.
- **Cœur 0 : divisions 64 bits natives** : les deux fonctions les plus
  chaudes après les crochets du profil Vita (0x08A99388 `__udivdi3` 2,7 %,
  0x08A998FC `__umoddi3` 2,8 % du code du jeu ; appelées entre autres par la
  conversion nombre → chiffres 0x08A39C48) remplacées par une division
  native (`patch_native.py` FUNCTIONS64, `native_funcs.cpp`). PC : mode de
  vérification, 65 536+ appels de chaque, **0 écart** ; empreinte
  `7aa828f82c773ab5` et 4 captures identiques. Version 0.0.83-perfl.
- **Banc D** (même VPK, `ux0:data/burnout/no_native.txt` pour couper) :
  divisions natives coupées **10,28 ms/image** (p99 10,52), actives
  **9,25 ms** (p99 9,43), empreinte `0b86387cdb031e18` identique :
  **−1,03 ms (−10 %) sur le code du jeu**. Gardées.
- **Mode 60 réel** (0.0.83-perfl + `fps60.txt`, sans pas unique, Compact) :
  compteur VSH du joueur **~40 i/s**, saccadé (images de 1 ou 2 vblanks).
  Charge : **cœur 1 95-97 % (fil de décodage saturé)**, cœur 2 79-89 %,
  cœur 0 77-85 % (attend le décodage 3,6-5,7 ms/image). Fil de décodage
  (échantillons) : boucle de lecture de la liste 24 %, indices 14-19 %,
  enregistrement des dessins 14 %, commandes d'état 9-11 %, textures 13 %.
- 0.0.83-perfm : préchargement dans la boucle de lecture de la liste
  (256 o d'avance) : **aucun gain** (compteur VSH toujours ~40 i/s, la
  boucle garde 23-26 % des échantillons du fil de décodage). **Retiré.**
- **Ce qui borne le mode 60** : le fil GL est occupé **~25 ms par image**
  (perfl en mode 60 : 24,6-25,9 ms) → plafond ~40 i/s, exactement ce que le
  compteur affiche. Le fil de décodage (cœur 1) attend ensuite en fin
  d'image (phase 11 : 19-22 % des échantillons avec perfm). Pour 60 i/s il
  faut ramener le fil GL de ~25 à < 16,7 ms, et les deux autres cœurs aussi.
- **Optimisation c en mode 60** (0.0.83-perfn, hachage une image sur 4) :
  compteur toujours ~40 i/s, **le décor clignote par moments** (retour du
  joueur) ; fil GL « occupé » 26,5-28,4 ms/image alors que le cœur 2 n'est
  qu'à 72-84 % : le fil GL **attend** dans vitaGL (GPU ou anneaux GXM).
  **Rejetée**, retour à b. Test suivant : mode 60 en 480x272 (L au
  lancement) pour savoir si le GPU borne.
- **Nuit du 2026-11-13** (autonomie, tests Vita au réveil) :
  - profileur PC sur le fil de décodage et le fil GL
    (`PSPRECOMP_PROFILE_THREAD=decode|gl`, headless `--profile`) : pas de
    point chaud unique (décodage : boucle 13 %, fast_prim 12 %, flush 8 %,
    ge_command 8 % de son temps actif) ;
  - appels GL par dessin (pointeurs d'attributs, liaisons) : vitaGL ne fait
    que quelques écritures par appel, gain < 1 ms : non fait ;
  - boucles VFPU du jeu en natif : sémantique délicate (préfixes, matrices
    transposées) pour ~0,15 ms chacune : non fait ;
  - présentation en mode 60 : 2-9 ms/image (0,6-2 à 30) ; triple tampon,
    pas d'attente de vblank ; ~3 scènes par image (1024x544, 960x544,
    128x544).
  - Prêts sur la Vita : `0.0.83-perfo480` (480x272 forcé) et `0.0.83-perfp`
    (960x544, interrupteurs `no_fxaa.txt`, `offscreen_1x.txt` posés) ;
    `fps60.txt` posé. But : savoir si le GPU borne le mode 60.
- Écart affiché/sans affichage sur le cœur 0 (~13 ms) : contention mémoire
  (jusqu'à +6 ms, banc S), travail HLE du rendu sur le cœur 0 (copie +
  prépasse + attentes, ~3-5 ms), reste ~3-4 ms non attribué.

### Tests GPU du 2026-11-13 après-midi (0.0.83-perfo480 et perfp, fps60)
- **perfo480** (480×272 forcé) : present 0,5 ms (GPU quasi libre), pourtant 24-26 ms/image (~40 i/s). Charge : cœur 0 80 %, **cœur 1 98-100 %** (decode), cœur 2 83-86 % (gl 54 %, ge_front 18 %, sas_mix 8 %).
- **perfp** (960, FXAA coupé, effets 1x) : present 3,4-6,6 ms, 26-29 ms/image ; cœur 1 89-96 %.
- **Conclusion : la puce graphique n'est pas le frein.** Le frein est le processeur, d'abord le **décodage des listes (cœur 1, saturé)**, puis le fil GL (envoi des sommets 9-10 ms, appels de dessin 6-7 ms).
- Budget à 60 : ~65 ms de calcul par image (c0 ~20, c1 ~24, c2 ~21) pour 3 × 16,7 = 50 ms disponibles. Il faut retirer ~25 % **et** rééquilibrer, le cœur 1 en priorité.
- Compteur VSH (utilisateur) : perfo480 **49-50 i/s en pointe**, perfp 960 allégé **42 max**. Le GPU coûte donc quelques i/s en 960 (attente present 3-6 ms), mais la moyenne reste bornée par le CPU (cœur 1 à 100 % même en 480).
- Fichiers no_fxaa.txt et offscreen_1x.txt retirés de la Vita ; fps60.txt laissé.

### Cœur 1 contre cœur 2 (0.0.83-perfq et perfr, 2026-11-13 soir, mode 60, 960)
- **perfq** (phases du décodage détaillées, aucune autre modification) : la
  phase 5 « 24 % » de perfo480 était un artefact (le chemin rapide des PRIM
  héritait de la phase). Vraie répartition du fil de décodage : chemin rapide
  des PRIM 14-17 %, boucle 12-16 %, `flush` 27-30 %, commandes d'état 9-15 %,
  **triangles ombrés à plat (copies par triangle) 7-10 %**, attente du fil GL
  dans `submit_frame` **10-17 %** : le cœur 1 attendait le cœur 2.
- **perfr** : empreinte de la géométrie statique calculée par le fil de
  décodage au lieu du fil GL (PC : 5 captures identiques). Envoi des sommets
  du fil GL 9,5 → 6,3 ms, cœur 2 83-87 → 70-74 % ; mais cœur 1 **98-100 %**,
  image 26-27 → 27-29 ms ; compteur VSH : « l'impression que ça a baissé ».
  **Rejeté** (le hachage coûte plus que l'attente libérée). Les deux fils sont
  maintenant à égalité vers 26 ms : il faut alléger les deux.

- **perfs** (ombrage plat : triangles d'une seule couleur indexés, PC 5
  captures identiques, sommets -3,7 %) : phase « plat » du fil de décodage
  7-14 % → 2-3 %, cœur 1 98-100 % → 82-91 %, attente du fil GL 14-27 %.
  Image inchangée (~27 ms) : le cœur 2 borne. **Gardé** (cœur 1 libéré).
- **perft** : interrupteur `front_core0.txt` (fil ge_front sur le cœur 0 ;
  « h » : devant l'émulation). Testé avec « h » (émulation priorité 160,
  ge_front 150) : **cœur 2 83-92 → 65-72 %**, cœur 0 80-93 → 92-97 %,
  cœur 1 88-99 % ; image 24,4-27,4 ms (avant 25,8-29). Attente du front par
  l'émulation 4,5 → 0,1-1,6 ms, mais « interrupts » 2,5-3,7 → 6,8-7,4 ms
  (le front préempte l'émulation pendant les tranches d'interruption) et
  copie des listes 1,3 → 2,2 ms (les deux moitiés sur le même cœur). Le fil
  GL attend maintenant la puce graphique 6,5-10 ms (960) : bornes cœur 0,
  cœur 1 et GPU. Compteur VSH : **moyenne ~37, pointes 42, chutes à 15**.
  Les à-coups du journal (lectures de fichiers 100-500 ms pendant le
  streaming de la piste) existent aussi dans perfq/perfr/perfs (16-27 par
  session), pas propres à perft. **Rejeté** (pas de gain moyen, cœur 0 plein) ;
  `front_core0.txt` retiré de la Vita.

### Pilotage à distance et cache d'état GXM (0.0.83-perfu/perfv, 2026-11-13 soir)
- vitacompanion + NoLockScreen installés par l'utilisateur ; `tools/vita_remote/`
  (deploy, go_race synchronisé sur le journal, step/captures, measure) : mesures
  Vita sans intervention. Le jeu rejoue la dernière épreuve choisie (le test
  tourne maintenant sur la poursuite d'Airport Terminal, voiture de police).
- vitaGL, coût d'un dessin (mode détaillé, ~440 dessins/image) : avant 18,6-18,7 µs
  (programme de sommets 2,4, envoi final dont sceGxmDraw 8,3-8,8).
- **Cache d'état GXM** dans vitaGL (programme de sommets non re-patché, programmes
  et textures non renvoyés s'ils sont ceux du dessin précédent) : même version,
  même épreuve, `no_state_cache.txt` pour couper : **coupé 18,8-20,0 µs, actif
  16,8-18,4 µs** (programme de sommets 2,9 → 1,7) : **~1,5 µs/dessin, ~0,65 ms
  par image sur le cœur 2**. Captures : mêmes objets, écarts de contours dus au
  mouvement de la caméra. **Gardé.**

### Vérification du décor une image sur N, corrigée (0.0.83-perfw)
- Cause du clignotement de l'option c : un morceau que le jeu réécrit (couleurs
  de la route) n'était revu qu'une image sur 4 jusqu'à 3 changements comptés
  (~12 images d'escalier). Correction : un morceau vu changer une fois est
  vérifié à chaque image ensuite (adresses gardées après éviction).
- PC (course Compact, N = 4) : 4 captures sur 5 diffèrent, faiblement (aucun
  pixel à plus de 60/765 d'écart ; 0,02 à 3 % des pixels, sur la route) : la
  couleur d'un morceau peut arriver 1 à 3 images en retard, **une seule fois**
  par morceau (~0,1 morceau par image).
- Vita (poursuite Airport, même version, `probe_every.txt` 1 puis 4) : hachage
  **2,6-2,8 → 1,1 ms/image** (~1,6 ms sur le cœur 2), 36-96 morceaux « en
  retard » sur la session. **En attente du jugement visuel de l'utilisateur**
  (règle : pas de perte de qualité cachée) ; défaut inchangé (1).

- **Road Rage, piste la plus lourde (utilisateur, perfz, mode 60)** : 36-39 ms/image,
  cœur 1 85-96 %, attente GPU jusqu'à 18,7 ms : pire cas, référence pour le 60.

### Lectures d'horloge du fil GL (0.0.83-perfx)
- Une lecture d'horloge coûte 0,87 µs sur la Vita ; le fil GL en faisait 3 par
  dessin (temps des dessins et de l'envoi des sommets, statistiques seulement),
  **versions des joueurs comprises** : ~1,2 ms/image de travail sur le cœur 2.
- Correction : un dessin sur 16 chronométré, compté 16 fois (tous avec le mode
  détaillé, ou `time_every_draw.txt` pour comparer).
- Vita, même version, même scène (poursuite Airport, fenêtre 2700) :
  tous chronométrés gl 55,1 %, cœur 2 85 % ; 1 sur 16 **gl 48,8 %, cœur 2 79 %**
  (~1,6 ms/image). Le cœur 1 (décodage) est alors à 100 % et borne l'image
  (26,4-26,5 ms). **Gardé** (aucun effet sur l'image).
- Mode détaillé, découpe de l'envoi des sommets (ms/image) : entrée 1,8 (surtout
  les horloges), hachage des index 1,2-1,3, recherche dans le cache 0,9-1,0,
  liaison des tampons 0,4-0,5.

### Où part le temps du cœur 1 (0.0.83-perfy, chronos précis, 1 dessin sur 16)
- Les histogrammes de phases sont **biaisés** : l'échantillonneur tourne sur le
  cœur 2 et ne passe que quand ce cœur est libre. Mesures directes à la place :
  le décodage n'attend ni le fil GL (0,0 ms/image) ni les listes (0,1) : le
  cœur 1 est vraiment plein en course.
- Par image (poursuite Airport, ~440 dessins) : lecture des listes ~12-15 ms ;
  `flush` ~11-13 ms = cible 1,1 + matrices 2,4 + éclairage 1,0 + textures 3,4
  + autres réglages ~3,1 + sommets et enregistrement 2,2.
- Préchargement dans la sonde des textures en RAM : phase textures 10,3 → 9,3 %
  (bruit), image 26,5 → 26,0 : sous le seuil, **retiré**.
- Les captures d'écran à distance bloquent le jeu 1 à 15 s (encodage PNG) :
  fenêtres de mesure prises avant la capture.

### Nuit du 2026-11-13 au 14 : lectures asynchrones, cœur système (branche perf-core1-cache)
- **sceIoReadAsync vraiment asynchrone** (fil à part, PollAsync rend 1 tant
  qu'elle court ; `sync_io.txt` pour couper). Avant : lecture bloquante dans
  l'appel (~8 ms/flip en moyenne en Road Rage, lectures de dizaines de ms).
  Sur la Vita, std::thread n'existe pas (« Enable multithreading to use
  std::thread » : le jeu s'arrêtait) : pthread. PC : course chargée normalement.
- **Cœur système (3)** : l'utilisateur a installé CapUnlocker. Le mixage SAS et
  la sortie audio s'y placent s'ils y tournent vraiment (sceKernelGetCpuId),
  sinon restent sur leur cœur ; `no_system_core.txt` pour l'interdire.
  Journal : « [audio] output thread on the system core (3) », « [sas] mixer
  thread on the system core (3) ».
- **Mesure Silver Lake, Éliminateur, mode 60 (perfz + ces deux changements)** :
  cœur 0 70 %, cœur 1 82-84 %, **cœur 2 53 %** (gl 36 %, ge_front 16 %),
  cœur 3 ~11 % (sas 8 %, audio 3 %) ; image 28,8-30,1 ms ; fil GL : envoi des
  sommets 5,3-5,8, dessins 5,8-5,9, **attente de présentation 16,5-16,7 ms**
  (puce graphique, Silver Lake très chargé en feuillages) → borne GPU sur ce
  circuit en 960, puis cœur 1 (~24 ms de travail) et cœur 0 (~20 ms).
- **Même circuit en 480×272** (perfo480, Silver Lake Éliminateur, piste
  C3_V2) : attente de présentation **0,5 ms**, image 24-25 ms, **cœur 1
  98-99 %**, cœur 0 79-86 %, cœur 2 66 %. Conclusion : à Silver Lake en 960 la
  puce graphique fait attendre ~16 ms/image ; en 480 le cœur 1 (~24 ms de
  traduction) borne. Le 60 demande les deux : moins de travail GPU en 960
  (ou une résolution plus basse, à décider avec l'utilisateur) et ~8 ms de
  moins sur le cœur 1.
- Outils : captures à distance sans relevé des dessins (il figeait le jeu des
  secondes), menus synchronisés sur le journal (`boot_to_menu.sh`), écran
  rallumé à chaque appui (touches ignorées écran éteint).

## Piste 2a0 — audit des textures (2026-11-14 soir, branche perf-textures)

Notes du dev de Silent Hill: Origins §4.1-4.2 (fausses invalidations, palette
surveillée trop large, recherche qui ralentit avec la taille de la table).
Version **0.0.83-tex2** (= perf-core1-cache + audit, versions PERF seulement),
mode 60 (`fps60.txt`), 960x544, **poursuite d'Airport Terminal**
(`Tracks/B2/C1_V1`, l'épreuve rejouée par `go_race.sh`, même scène que
perfu-perfy), 10 fenêtres de course de 300 images. Journaux :
`perf_logs/tex1_airport_pursuit.log`, `perf_logs/tex2_airport_pursuit.log`.

Par image (valeurs stables d'une fenêtre à l'autre) :

| Mesure | Valeur |
|---|---|
| liaisons de texture | ~435 (cibles de rendu ~8), ~97 textures distinctes |
| table des textures | 120-227 entrées (éviction OK) ; cases directes ratées **~161/image** (32 cases) |
| sondes (`probe_hash`, textures en RAM) | ~33 textures, 220-420 Kio couverts |
| hachages complets | ~0,55 (tous périodiques, 1 image sur 64) ; **0 haché pour rien après une sonde** |
| envois de texture | 0 ; invalidations : 0-2 appels, 0 texture marquée |
| palettes par adresse de texture | **1** (aucune texture vue avec 2 palettes) |
| **chargements de palette (LOAD_CLUT)** | **~370, ~365 Ko copiés et hachés**, ~100 adresses de palette distinctes, ~30 identiques à la palette déjà chargée |

Temps (cœur 1, 1 liaison / 1 chargement sur 16, ms/image) :

| Poste | Mesuré | Remarque |
|---|---|---|
| liaison de texture (total) | 5,2-6,1 | perfy sans sous-chronos : 3,3-3,4 → ~2 ms d'horloges de l'audit |
| dont recherche (clé + table) | 1,20-1,27 | ~0,4 d'horloges incluses |
| dont vérification | 1,5-2,2, **sonde 0,8-1,4** | |
| dont fin (échantillonnage) | 0,65-0,70 | |
| **chargements de palette** | **3,05-3,40** | hors « texture binding » (commandes d'état) ; ~0,6 d'horloges incluses |

Conclusions :
- **Pas de fausse invalidation** chez nous (le gros gain de Silent Hill ne
  s'applique pas) : aucun hachage complet inutile après une sonde, aucun envoi,
  pas de variantes de palette, table stable.
- Le coût est sur le **chemin « déjà en cache »** : ~3,4 ms de liaison (perfy)
  **plus ~2,5 ms de chargements de palette** jusque-là non attribués :
  ~5,5-6 ms du cœur 1 (saturé à 98-100 %) pour les textures et palettes.
- La table grossit sans ralentir (éviction) mais les 32 cases directes
  ratent ~161 fois par image (passage par `unordered_map`).

Liste proposée (estimations, pas des mesures ; à valider avant de coder) :

| # | Changement | Gain estimé (cœur 1) | Risque |
|---|---|---|---|
| T1 | LOAD_CLUT : ne plus recopier et rehacher une palette dont la mémoire n'a pas changé (empreinte gardée par adresse + taille, palettes « statiques » de la piste et des voitures comme dans la prépasse `index_in_guest`) ; d'abord découper copie / hachage | 1,5-2,5 ms | moyen : palettes réécrites (route, peintures) à détecter |
| T2 | Sonde par image des ~33 textures en RAM : ne sonder que celles dont la mémoire peut changer (même règle statique que T1, écritures du jeu repérées) | 0,5-1 ms | moyen : le clignotement de l'option c rappelle qu'une vérification espacée sans savoir qui écrit est dangereuse |
| T3 | Table directe de 32 → 256 cases (ou mémo 4 voies comme Silent Hill) | 0,2-0,5 ms | faible (le raccourci « même état » a déjà été rejeté sans gain) |


### T1 mesuré (0.0.83-tex3 puis tex4, poursuite Airport, mode 60, 960)
- PC (course Compact rendue, `--gl --async-ge`) : 5 captures identiques à
  l'octet avec et sans le cache (tex3 et tex4).
- **tex3** (table `unordered_map`, audit qui recopiait chaque palette) : ~268
  chargements réutilisés sur ~377 ; palettes 3,13-3,20 → 2,34-2,44 ms ; image
  27,0 contre 27,0 ms (5 paires) : biais de l'audit (copies hors chrono en plus
  quand le cache est actif) et ~4 µs par chargement réutilisé.
- **tex4** (256 cases directes, audit des palettes allégé), `clut_cache_ab.txt`
  (alterne par rapport de 300 images) : ~203 réutilisés sur ~370 (collisions) ;
  palettes **3,10-3,25 → 2,31-2,50 ms** ; image par fenêtre active contre la
  moyenne des deux fenêtres coupées voisines : −0,8, −0,7, −0,35, −0,7, −0,55,
  −0,4 → **−0,6 ms/image** (~38,5 → ~39,3 i/s). **Gardé.**
  Journaux : `perf_logs/tex3_airport_pursuit_ab.log`, `perf_logs/tex4_airport_pursuit_ab.log`.
- Reste à gagner sur les palettes : collisions de la table directe (203 au
  lieu de ~270 réutilisés), et le premier chargement de chaque palette par
  image (~100 copies + empreintes de 1 Kio).


## Rendu natif, étape 1 : qui produit les dessins ? (2026-11-15, PC, course Compact)

Consigne de l'utilisateur : « ne rien émuler ». Outil : veille d'écriture
agrégée (`PSPRECOMP_WATCH_WRITE=0x08400000`, `_SIZE=0x200000`,
`PSPRECOMP_WATCH_WRITE_AGG=1` : écritures comptées par adresse de retour et
opcode, dernier écrivain gardé par mot) + `PSPRECOMP_BURNOUT_ATTRIB=900` :
chaque mot décodé, PRIM et sommet attribué à son écrivain (ou à sa région de
1 Mio s'il est hors des tampons de listes). Journaux :
`perf_logs/research_watch_compact_pc.txt`, `perf_logs/research_attrib_compact_pc.txt`.

Par image de course (704 images) : 20 670 mots décodés, 4 006 PRIM,
37 482 sommets.

| Origine | Mots | PRIM | Sommets |
|---|---|---|---|
| listes statiques 0x0970xxxx | 42,7 % | 54,8 % | 53,0 % |
| listes statiques 0x0960xxxx | 18,5 % | 20,8 % | 21,2 % |
| listes statiques 0x0920xxxx | 2,8 % | 14,7 % | 13,2 % |
| listes statiques 0x0930xxxx | 0,7 % | 3,8 % | 2,1 % |
| listes de l'image (tampons 0x084/0x085), écrites par 0x08A63048 (ra 0x08842ADC, 0x088437A8), 0x08A63984 (ra 0x0884CAA8, 0x08A63190, 0x08844720), 0x08855C58, 0x08841C34… | ~33 % | ~5 % | ~10 % |

Écrivains des tampons (veille) : 0x08A39934 (appelé de 0x08A621A0, copies
en bloc, ~37 % des écritures), 0x08A63048, 0x08A63984 (émetteurs de
matrices/états/CALL), 0x089F5E94 (sommets/indices/PRIM directs, 2D/effets).

**Conclusion** : le jeu (style RenderWare PSP) ne fabrique presque aucun
dessin par image ; ses listes de l'image posent matrices et états puis
appellent des **listes toutes faites stockées avec les modèles (piste,
voitures)**, qui ne changent pas. ~64 % des mots, ~94 % des PRIM et ~90 %
des sommets décodés par le cœur 1 viennent de ces listes statiques. Le
cache des sous-listes actuel n'évite que leur copie, pas leur décodage.

Étape 2 proposée : décoder **une seule fois** chaque liste statique en
« gabarit » de dessins (sommets déjà en tampons GPU, index, états écrits par
la liste, dépendances à l'état hérité), puis à chaque CALL rejouer le gabarit
avec les matrices et l'état courants (§5 des notes de doroman : état hérité,
état de sortie, données pointées). Cible : la majeure partie de la lecture
des listes (~12-15 ms) et une partie du flush sur le cœur 1.


### Road Rage US C1 (0.0.83-tex8 = T1 + T2a + T2b, mode 60, 960, 2026-11-15 nuit)
Course lancée par l'utilisateur, conduite à la main. 11 fenêtres de course :
image ~32-33 ms (~31 i/s), décodage 10,2, enregistrement 11,1, **attente du
GPU (present) 18,7 ms/image** ; charge cœur 0 ~75 %, **cœur 1 ~66-75 %**,
cœur 2 ~55 %. Sur ce circuit le frein est **la puce graphique**, pas le
cœur 1 (comme perfz : attente GPU jusqu'à 18,7 ms). Le 60 en 960 demande donc
aussi de réduire le travail GPU (piste 2j : surcouches, effets plein écran,
anticrénelage, shaders), en plus du cœur 1 (Airport, Silver Lake en 480).
Journal : `perf_logs/tex8_roadrage_usc1.log`. (Les chronos des runs du
décodage ne s'affichent pas : ge_render.cpp n'a pas PERF_COUNTERS, à corriger.)


## Rendu natif, étape 2 : gabarits des sous-listes statiques (nuit du 2026-11-15)

Mesure de départ (0.0.83-tex9/tex10, poursuite Airport, mode 60, 960) : le
fil de décodage passe **~18-19 ms/image dans les runs des sous-listes
statiques** (~23 000 mots) dont **~11 ms de flush** (~320 lots, ~32 µs par
lot) et ~8 ms de lecture/décodage ; ~5-6 ms dans les autres runs.
Les listes statiques contiennent par image : 3 775 PRIM, 395 VADDR/VTYPE,
201 matrices monde complètes (3A + 12×3B), ~180 blocs matériau complets,
193 BBOX/BJUMP (journal `perf_logs/research_attrib_compact_pc.txt`, opcodes).

**Gabarit** (`ge_run_static`, ge_gl.cpp) : un run statique décodé une fois
par état d'entrée (empreinte : registres utiles, état GL hors tampon
d'affichage, uniformes hors matrices caméra ; lumières, texgen et monde hérité
seulement si le run les lit) est rejoué : ops et données recopiées (offsets
recalés), world×view et projection recalculées pour la caméra de l'image,
BBOX refaits, textures touchées, état de sortie appliqué. Vérifié par deux
décodages identiques avant tout rejeu, puis un rejeu sur 64 redécodé et
comparé. PC (course Compact rendue, `--cache-sublists`) : ~85 % des runs de
8 mots ou plus rejoués, 0 écart, **5 captures identiques à l'octet** à chaque
version.

Vita, A/B alterné par rapport de 300 images (`templates_ab.txt`), poursuite
Airport, mode 60 :

| Version | Changement | Listes statiques coupé → actif (ms/image) | Image |
|---|---|---|---|
| tex11 | un gabarit par segment, empreinte complète | 19-21 → **54** | 31 → 62 ms |
| tex12 | idem, empreinte réduite, segments < 8 mots décodés | 18,9 → 22,5 (flush 11,2 → 1,2) | 28 → 32 ms |
| (PC) | un gabarit par appel entier | — | ~7 rejeux/image seulement (parties éclairées) : abandonné |
| tex13 | chronos par étape (1 sur 16) | 19,1 → 22,1 | — |
| tex14 | uniformes compacts, table directe, pointeurs de textures | 19,1 → 21,4 | 28,5 → 30,5 |
| tex15 | état de sortie allégé, empreintes d'uniformes groupées, préchargement | 19,95 → 20,7 | ~30 → ~30 |

Coût d'un rejeu (tex15, ~518 rejeux/image, chronos inclus) : empreinte ~6 µs,
recherche + BBOX ~6,6, textures ~2,2, copie ~5,6 (175 Kio/image), état ~7,4 :
**~23-25 µs contre ~29 µs pour décoder le même run**. Le rejeu supprime le
flush mais relit ses propres données froides : sur la Vita, décodage et
rejeu sont tous deux bornés par la mémoire. **Aucun gain sur l'image :
désactivé par défaut** (`templates.txt` / `PSPRECOMP_BURNOUT_TEMPLATES=1` pour
l'activer). Pistes si on y revient : faire lire au fil GL les données du
gabarit en place (sans copie), un format de gabarit contigu et préchargé en
entier, ou intercepter plus haut (fonctions du jeu) pour ne plus produire ces
listes du tout.

Journaux : `perf_logs/tex10_airport.log` à `tex15_airport_ab.log`.



## Rendu natif, étape 3 : la piste (plan, 2026-11-15, validé par l'utilisateur)

Consigne : « il faut que ce soit natif, plus d'émulation » ; plusieurs
semaines acceptées, autonomie. Audit honnête (même jour) : aucune fonction de
rendu n'était native ; tout passe par le chemin GE.

Ce qu'on sait (FONCTIONS.md, section Rendu) : la piste est dessinée par
`passe_piste` 0x08A352E8, 17 tronçons ; chaque tronçon a des listes toutes
prêtes (`+0xCB4`, `+0xD24`, `+0xDF4`, `+0xD84`) qui contiennent leurs
matrices monde, textures, états, BBOX/BJUMP et PRIM. PC, course Compact
(704 images) : sur ~20 100 mots décodés par image, ces listes (régions
0x096/0x097) en font **62 %**, avec **~76 % des PRIM et des sommets** ; elles
posent ~177 blocs matériau par image (~177 des ~435 lots).

Pourquoi les gabarits ont échoué (~24 µs le rejeu, ~518 rejeux par image) :
empreinte de tout l'état GE hérité (6 µs), copie des ops et données dans la
trame (5,6 µs, 175 Kio/image), réapplication de l'état de sortie (7,4 µs),
recherche + BBOX (6,6 µs). Un gabarit par appel entier ne se rejouait
presque jamais : les parties éclairées changeaient à chaque image.

Plan « tronçon natif » :
1. **Conversion une fois** (au premier appel) de chaque liste de tronçon en
   objet natif : sous-maillages (sommets en tampon GPU, index), matériaux
   (programme, états GL, texture par clé), matrices monde, boîtes BBOX, et
   la liste des valeurs **continues** qu'il lit de l'appelant (caméra,
   lumières, brouillard) traitées comme des entrées, pas comme une clé.
2. **Clé d'entrée réduite** : seulement les registres discrets que la liste
   lit sans les écrire (activations, modes) ; les valeurs continues sont
   passées en uniformes à chaque image (fini l'échec « parties éclairées »).
3. **Rejeu sans copie** : une seule op par appel (`PlayNative` : objet,
   variante, masque de visibilité des BBOX, uniformes du jour) ; le fil GL
   exécute les ops de l'objet **en place** (données propres à l'objet,
   immuables).
4. **État de sortie** : registres écrits appliqués, caches dérivés du
   décodeur marqués à recalculer (pas reconstitués).
5. Vérification : captures PC identiques à l'octet (5 images, course
   Compact), puis A/B Vita alterné (`native_ab.txt`).

Étiquette honnête : la conversion lit un format de fichier (les listes
fixes des modèles), ce n'est pas de l'émulation ; le déclencheur reste le
CALL GE écrit par le jeu (frontière) tant que `passe_piste` n'est pas
remplacée. Gain attendu (à mesurer) : jusqu'à ~10 ms par image sur le cœur 1
(décodage ~5 ms + flush ~177 × 32 µs) ; ensuite les objets placés, les
voitures, puis la logique du jeu (cœur 0 ~21 ms en mode 60).


### Piste native : mesures Vita (2026-11-15, Tracks/B2/C1_V1, mode 60, 960, A/B `native_track_ab.txt` par fenêtre de 300 images)

PC à chaque version : 5 captures de la course Compact identiques à l'octet,
0 écart de vérification ; ~9 tronçons sur ~10,6 rejoués par image, ~90 %
des morceaux visibles.

| Version | Changement | Image coupée → active | Notes |
|---|---|---|---|
| tex21 | premier essai (morceaux autonomes) | 33,5 → **40,7 ms** | cœur 1 97 → 51 %, mais fil GL 21 → 40 ms (présent 1 → 13 ms) : ~2 700 Uniform4 et ~600 Enable par image (PC, `PSPRECOMP_BURNOUT_OPCOUNT`) |
| tex22 | doublons d'état sautés au rejeu, `set_slot` ignore les valeurs inchangées | 33,4 → **28,9 ms** | listes statiques 22,1 → 12,4 ms |
| tex23 | ops gardées rejouées par plages | 33,4 → **28,6 ms** | fil GL « other ops » ~6,5 ms (lecture des ops froides) |
| tex24 | morceaux delta (sans l'état laissé identique) | 34,1 → 37,5 ms | **rejeté en l'état** : delta reconstruit à chaque conversion (cartes, allocations), listes statiques 12,5 → 27,8 ms |
| tex25 | delta construit une fois, au premier rejeu (tableaux plats) | 33,5 / 30,6 → **29,3 / 25,6 ms** | moyenne ~32,0 → ~27,5 ms (**−4,6 ms**) ; la fenêtre sans conversion : 30,6 → 25,6 ms |

**Gain retenu : environ −4,6 à −5 ms par image** (~31 → ~36 i/s sur cette
course). Avec la piste native, la charge passe à : cœur 0 (logique du jeu)
~89 %, cœur 1 ~85 %, cœur 2 (fil GL + front GE) ~91 % : les trois cœurs
sont proches de la saturation, plus un seul goulot.


### Cœurs 0 et 2 : musique et front GE sur le cœur 3 (2026-11-15, même course, piste native active)

- **Cœur 3 utilisable** (CapUnlocker) : masque 0x80000, `cpu 3` confirmé
  (`GE front end: mask 0x80000`, `ge_front(c3)`).
- tex26, front GE alterné cœur 2 / cœur 3 (`front_core3_ab.txt`) : cœur 2
  92 → 72 %, mais image 25,8 → 25,7-26,3 ms : **pas de gain**, le cœur 0
  bornait (89 %). Gardé en option (fichier), pas par défaut.
- **tex27, MP3 décodés d'avance sur le cœur 3** (fil `music_decode`,
  jusqu'à 3 blocs de 2048, jamais à moins de 256 Kio de la fin : boucles et
  fin restent sur le fil du jeu ; PC : 2 fichiers entiers identiques au
  sample) : `sceAtracDecodeData` ~1,4 ms/image du cœur 0 → disparaît des
  imports ; `music_decode(c3)` 6,5 % ; le cœur 0 a ~3 ms de marge
  (attente de vblank 2,6-3,3 ms). Image ~26 ms (inchangée : cœur 2 à 92 %).
- tex27 + front GE alterné : cœur 2 92 → 72 %, image 26,0 → 25,9 ms. Avec
  les deux, **aucun cœur ne sature** (0 : 84 %, 1 : 86 %, 2 : 72 %) : la
  chaîne jeu → décodage → GL (~22 ms par étape) borne l'image. Prochain pas :
  alléger ensemble le cœur 0 et le cœur 1 (objets et voitures natifs).


### Où on en est (2026-11-15 midi, tex28-tex31)

- **Sondes GPU avec la piste native** (tex28/29, `all_probe.txt`, modes
  alternés par fenêtre ; scène en mouvement, mesures bruitées, fenêtres de
  fin de course retenues) : normal 25,8 ms (attente GPU 6,6) ; un triangle
  par dessin 24,5 ms (0,6) ; fenêtre 1×1 24,5 ms (0,5). → **chaîne CPU seule
  ~24,5 ms**, et le GPU ajoute ~1-7 ms selon la scène. Jeu de sondes 1
  (découpe 32×32) : attente GPU encore ~10 ms dans une fenêtre → le coût GPU
  serait plutôt le découpage en tuiles (géométrie) que l'ombrage ; à refaire
  sur une scène immobile.
- **Objets natifs** (listes de PRIM seules) : aucune n'est rejouable en
  l'état : ce sont surtout les voitures (régions 0x092/0x093, format 0x122
  et 0x14322 avec os), qui bougent et sont éclairées ; il faudra les
  intercepter au niveau du jeu (`dessin_sous_objet`), matrice monde et
  lumières en entrées. Code gardé, coupé (`native_objects.txt`).
- **Sommets 0x122 lus en place** (pas PSP 14, complétés à 16 par le fil GL ;
  PC identique) : tex30 A/B 25,9 → 25,8 ms : **sous le seuil, coupé** par
  défaut (`pad_in_place_ab.txt` pour mesurer).
- **tex31 = version de test** : piste native **active par défaut**
  (`no_native_track.txt` la coupe), MP3 d'avance sur le cœur 3. Vita, sans
  aucun fichier de bascule, même course : ~8,7-11,7 tronçons natifs par
  image, **~25,8-26 ms par image** en course (contre ~33,4 ms ce matin avec
  T1/T2a seuls) : **~30 → ~38-39 i/s** sur cette course en mode 60.
- Charge en course (tex31) : cœur 0 84 %, cœur 1 85 %, cœur 2 90 % : la
  chaîne jeu → décodage → GL borne, chaque étape ~22 ms.

- **Sondes GPU sur scène immobile** (tex31, course en pause, jeu 3, modes
  par fenêtre de 300 images, 6 fenêtres) : normal 31,8-32,0 ms (attente à la
  présentation 14,6-14,9) ; un triangle par dessin 28,5-28,7 (8,8-8,9) ;
  fenêtre 1×1 28,9-29,1 (9,1-9,4). Les dessins ne pèsent que ~3 ms d'attente
  GPU ; **~9 ms d'attente restent sans dessins** : présentation, passes de
  rendu vers texture, ou cadence d'affichage (à éclaircir avant tout travail
  sur le GPU).

Pour aller vers 60 (chaque étape sous 16,7 ms), dans l'ordre :
1. voitures et objets au niveau du jeu (`dessin_sous_objet` natif : matériau
   en cache par sous-objet, matrice et lumières en uniformes) — cœur 1 ;
2. fil GL : moins d'appels vitaGL (GXM direct) et le hachage des sommets
   fixes (suivi des écritures du jeu par page) — cœur 2 ;
3. code du jeu (cœur 0, ~17 ms de `user_main`) : fonctions chaudes en natif
   (profil `out/research/prof/`, boucles VFPU 08A76B1C, 08A75D98…) ;
4. GPU (scène immobile + sondes, puis découpage en tuiles / passes).

## Proposition (à valider, > 1 journée) : le flush sur un autre cœur

Bilan des essais de la nuit pour **réduire** le travail du cœur 1 (gabarits,
mémos des uniformes, regroupement en espace monde) : aucun ne gagne, le fil
de décodage est borné par la mémoire (lectures dispersées), pas par le calcul.
Il faut **répartir** ce travail.

Mesures (poursuite Airport, mode 60, 960, 0.0.83-tex17/tex19, fenêtres sans
essai) : image ~29,5-30 ms ; cœur 1 à 100 % : **lecture des listes ~12-13,5
ms + flush ~15,2-15,5 ms** (~435 lots) ; cœur 2 ~55 % (fil GL ~16 ms, front
GE ~5 ms) ; cœur 3 (cœur système, CapUnlocker) ~12 % (SAS + sortie audio,
~3,6 ms) ; cœur 0 ~70 %.

**Coût mesuré de la passation** (`snapshot_probe.txt`, 0.0.83-tex19) : copier
à chaque lot ce que lit le flush (registres, matrices, runs et index du lot)
dans un anneau : **~1,75 ms/image** (635 Kio, horloges comprises) ; une copie
des seuls registres changés depuis le lot précédent devrait descendre sous
1 ms.

Gain attendu : cœur 1 ~13,5 + ~1-1,75 = **~15 ms** (sous 16,7) ; le flush
(~15 ms) sur le cœur 3 quand il est disponible (CapUnlocker, ~85 % libre :
juste), sinon sur le cœur 2 (alors le fil GL + front GE + flush ~36 ms :
il faudrait aussi alléger le fil GL). Pour Airport c'est le premier pas
vers 60 ; Road Rage US C1 reste borné par le GPU (~18,7 ms d'attente).

Travail : le flush et tout ce qu'il possède (état GL et uniformes en cache,
textures, cibles, régions de scène, dessins tenus/différés, soleil) passent
au nouveau fil ; le fil de décodage ne lui envoie que des événements dans
l'ordre (lot + registres changés + matrices, transferts/invalidations de
textures, present). Vérification : captures PC identiques à l'octet, puis
A/B Vita.

## Hypothèses et mesures

| Date | Hypothèse | Changement | ms avant | ms après | Décision |
|---|---|---|---|---|---|
| 2026-11-13 | Géométrie statique vérifiée une image sur 4 (option c) | `kOptimisations` c | ~40 i/s | ~40 i/s, clignotements | **Rejeté** |
| 2026-11-13 | Préchargement dans la boucle de lecture des listes (cœur 1) | `ge_run` | ~40 i/s | ~40 i/s | **Rejeté** (aucun gain) |
| 2026-11-13 | __udivdi3/__umoddi3 du jeu en divisions natives (cœur 0) | `patch_native.py` FUNCTIONS64 | banc 10,28 | banc 9,25 | **Gardé** (−1,03 ms, −10 %) |
| 2026-11-13 | Préchargement dans le hachage de la géométrie statique (fil GL) | `fnv` + `__builtin_prefetch` | hachage 7,2-8,1 | hachage 2,4-2,9 | **Gardé** (−5 ms cœur 2) |
| 2026-11-13 | Copie des listes partagée cœurs 0 et 2 | `ge_front_copy_split` | enqueue 2,86 (copie 1,87) | enqueue 2,25 (copie 1,25) | **Gardée** (~0,6 ms, PC identique) |
| 2026-11-13 | Registres GPR invités en variables locales C++ (moins d'accès à `ctx`) | `lower_gpr_locals.py`, banc C vs B (Vita, banc sans affichage, même course, empreinte `0b86387cdb031e18` identique) | 9,17 (flip moy.), p99 9,30 | **12,07**, p99 12,32 (+31 %) | **Rejetée** : rangement/relecture des 31 registres à chaque sortie et appel coûte plus que le gain ; code +23 %. Variante D (FPR en plus) non poursuivie sous cette forme. |
| 2026-11-13 | Empreinte de la géométrie statique sur le fil de décodage (cœur 1) | `record(Op::Draw)` + `fnv` | image 26-27 ms | 27-29 ms, cœur 1 100 % | **Rejeté** |
| 2026-11-13 | Ombrage plat : triangles uniformes indexés au lieu de copiés | `decode_prim` | fil de décodage plat 7-14 % | 2-3 %, cœur 1 -8 points | **Gardé** (image inchangée, cœur 2 borne) |
| 2026-11-13 | Fil ge_front sur le cœur 0, devant l'émulation | `front_core0.txt` « h » | ~40 i/s | ~37 (pointes 42, chutes 15), cœur 2 -20 points, cœur 0 97 % | **Rejeté** |
| 2026-11-13 | Cache d'état GXM dans vitaGL | `vglEnableStateCache` | 18,8-20,0 µs/dessin | 16,8-18,4 µs/dessin (~0,65 ms/image cœur 2) | **Gardé** |
| 2026-11-13 | Décor vérifié 1 image sur 4, morceaux changeants à chaque image | `probe_every.txt`, `g_geometry_ever_changed` | hachage 2,6-2,8 ms | 1,1 ms (~1,6 ms cœur 2) | **Rejeté** : l'utilisateur voit les feux des voitures clignoter (Road Rage, piste la plus lourde, ~250 morceaux en retard) ; confirmé : sans lui, plus de clignotement (cache d'état GXM et autres changements hors de cause) |
| 2026-11-13 | Fil GL : 1 dessin sur 16 chronométré | `draw()`, `time_every_draw.txt` | gl 55,1 %, cœur 2 85 % | gl 48,8 %, cœur 2 79 % (~1,6 ms) | **Gardé** |
| 2026-11-13 | Raccourci de bind_texture (même état de texture que le flush précédent) | `g_texture_memo` (PC 5 captures identiques) | textures 3,31 ms/image | 3,31 ms/image | **Rejeté** (aucun gain) |
| 2026-11-14 | Audit des textures (piste 2a0) : fausses invalidations ? | `TEX_AUDIT`, 0.0.83-tex2 | liaison 3,4 ms/image | — | **Mesure seulement** : aucune fausse invalidation ; chargements de palette ~2,5 ms/image découverts ; T1-T3 proposés |
| 2026-11-14 | T1 : palettes statiques copiées et hachées une fois par image et par adresse | `g_clut_cache` (256 cases), 0.0.83-tex4, A/B alterné | palettes 3,2 ms, image ~26,6 | palettes 2,35 ms, image −0,6 ms (6 paires) | **Gardé** (PC captures identiques) |
| 2026-11-14 | T1 à 512 palettes, index multiplicatif | `g_clut_cache`, 0.0.83-tex5, A/B alterné | réutilisés ~203, palettes 3,2 ms | réutilisés ~264, palettes 2,05 ms ; image −1,0 / −1,05 / −0,75 (3 paires) | **Gardé** (~−0,9 ms/image au total pour T1) |
| 2026-11-14 | T3 : 256 cases directes pour les textures | `g_texture_slots`, 0.0.83-tex5 | ratés ~161, recherche 1,20-1,27 ms | ratés ~41, recherche 1,05-1,16 ms | **Rejeté** (~−0,1 ms < 0,3) ; journal `perf_logs/tex5_airport_pursuit_ab.log` |
| 2026-11-15 | T2a : préchargement 1 Kio en avant dans la sonde des textures en RAM | `probe_hash`, 0.0.83-tex6, A/B alterné | sonde ~1,3 ms | sonde ~0,75 ms ; image −0,3 à −0,35 ms (fenêtres voisines) | **Gardé** (au seuil, sans risque). Les ~33 textures sondées par image sont toutes en mémoire statique (~220 Kio), aucune changée en course |
| 2026-11-15 | T2b : textures en mémoire statique jamais vues changer sondées 1 image sur 4 | `ever_changed`, 0.0.83-tex7, A/B alterné | sondes ~34/image, sonde ~0,55 ms | sondes ~9, sonde ~0,19 ms ; image −0,5/−0,5/−0,05/−0,4/−0,2 → ~−0,3 ms | **Gardé sous réserve** du contrôle visuel de l utilisateur (0 texture changée en course) |
| 2026-11-15 | Gabarits des sous-listes statiques (décodées une fois, rejouées) | `ge_run_static`, tex11-tex15, A/B alterné | listes statiques ~19-20 ms | 20,7 ms au mieux (flush 11 → 1,2 mais rejeu ~24 µs/run) | **Rejeté** (aucun gain, désactivé par défaut ; PC exact à l'octet) |
| 2026-11-15 | Mémos des entrées des uniformes du flush (viewport, profondeur, brouillard, texenv, alpha, format, texgen) | `flush_memo_ab.txt`, 0.0.83-tex17 | états et uniformes 13,4-13,8 ms, format/éclairage 1,35-1,43 | 14,2-14,3 ms, 1,50-1,53 | **Rejeté** (plus cher : les uniform4 ne sont pas le coût ; PC captures identiques) |
| 2026-11-15 | 2e : regroupement des PRIM non éclairés en espace monde (merge all, sommets transformés par le CPU) | `merge_ab.txt`, 0.0.83-tex18 | ~437 lots, flush 15,5 ms, décodage ~13 ms, image ~30 ms | ~313 lots, flush 12,7 ms, **décodage ~42 ms, image ~56-60 ms** | **Rejeté** (PC : écarts invisibles, max 3/765 sur 0,2 % des pixels ; mais le chemin de transformation tue le cœur 1) |
| 2026-11-15 | tex31 (piste native par défaut) en jeu réel par l'utilisateur | courses libres Airport puis Road Rage US, comparées à sa partie tex16 du même jour (courses différentes : tendance, pas A/B) | Airport ~23-31 ms, US ~30-36 ms | Airport ~24-34 ms, **US ~34-43 ms** (décodage 14-20 au lieu de 13-18, lots 370-590 au lieu de 230-400) | **Gain non confirmé en jeu** : le −5 ms de la poursuite ne se retrouve pas ; US plus lent. tex16 remise. L'utilisateur choisit de passer au rendu natif au niveau du moteur (producteurs de dessins) avant d'enquêter. Journaux `perf_logs/user_tex31_play.log`, `perf_logs/user_tex16_play.log` |
| 2026-11-15 | Plafond des voitures natives : `dessin_sous_objet` 0x08842A84 sauté (voitures invisibles, objets posés et piste dessinés) | sonde `probe_no_objects[.txt/_ab.txt]`, 0.0.83-tex32 (unité 0015 recopiée et repatchée), poursuite Airport auto, 5 courses ; même fenêtre comparée entre une course sans sonde et une course sonde toujours active (le jeu rejoue à l'identique : ±0,3 ms entre courses) | fenêtres 2700/3000/3300/3600 : 31,9 / 28,6 / 25,7 / 25,6 ms | 29,6 / 24,9 / 23,1 / 23,0 ms (**−2,3 à −3,7, ~−2,8 ms**) ; cœurs 0/2 restent à 85-93 % | **Mesure** : les voitures coûtent au plus ~2,8 ms par image ; même gratuites, l'image reste à ~23-25 ms. Le natif doit couvrir aussi la piste, les objets posés, le fil GL et le code du jeu (cœur 0) pour viser 16,7. Journaux `perf_logs/tex32_probe_objects_*.log` |
| 2026-11-15 | Plafond d'un rendu natif : passe_piste 0x08A352E8 sautée (piste + objets posés), ou rendu_image 0x08A36D78 sauté (tout le 3D) | sonde `probe_render.txt` (track / all), 0.0.83-tex33, poursuite Airport auto, 3 courses | normal en régime : ~25,5 ms, user_main ~16,9 ms/flip, cœurs 85/87/92 % | **sans piste : ~17-18 ms** (user_main ~12,1, cœurs 92/45/43 %) ; **sans 3D : 16,5 ms** (plafonné par l'écran, user_main ~5,7, cœur 0 45 %) | **Mesure décisive** : le code du jeu seul tient en ~5,7 ms ; la passe de piste coûte ~8 ms par image dont ~5 ms de code du jeu sur le cœur 0 (tri des tronçons et objets posés, écriture des listes) : la piste native au niveau du GE n'en enlevait qu'une partie. Cible : `passe_piste` native au niveau du jeu. Journaux `perf_logs/tex33_render_*.log` |
| 2026-11-15 | Mélangeur audio du jeu en natif (3 boucles VFPU de l'unité 0156, ~45 % des échantillons du code du jeu dans le profil Vita) | crochets `burnout_hook_*`, hôte sauf dernier bloc ; PC : ~25 000 appels identiques à l'octet, 5 captures identiques ; 0.0.83-tex34, 2 courses (mêmes fenêtres) | 25,9 / 25,9 ms, SND 1,6, user_main 16,8-17,1 | 25,9 / 25,8 ms, SND 1,3, user_main 16,9-17,0 | **Coupé par défaut** (< 0,3 ms ; l'image est bornée par le fil GL, pas le cœur 0). Le profil surévaluait le mélangeur (échantillons hors course). Code gardé, `native_mix.txt` pour remesurer quand le cœur 0 bornera. Journaux `perf_logs/tex34_mix_*.log` |
| 2026-11-15 | Fil GL : chaque Draw d'un tronçon natif garde son entrée de géométrie (plus de hachage des runs ni de recherche) | `draw_cache_ab.txt`, 0.0.83-tex35 | upload 8,7-8,9 ms, image ~28 ms (fenêtre 3000) | upload 8,7 ms, image 28,3 ms | **Rejeté** (aucun gain : la mesure détaillée surestimait la recherche ; le coût est le hachage des sommets). Coupé par défaut. Mesure détaillée (`gl_detail.txt`, tex34) : glDrawElements ~15 µs par dessin dont ~7,7 « reste » (sceGxmDraw), hachage des sommets 601 Kio/image. Journaux `perf_logs/tex35_draw_cache_ab.log`, `out/remote/tex34_gl_detail.log` |

## Nuit du 2026-11-15 au 16 : fil GL et piste regroupée

Mesures et constats (Vita, poursuite Airport, 0.0.83-tex34/35, `gl_detail.txt`) :
- le **fil GL borne l'image** (occupé ~25,4 ms par image en régime) ; 469 dessins
  par image dont **~410 pour la piste** (290 morceaux natifs) ; glDrawElements de
  vitaGL ~15 µs par dessin (dont ~7,7 « reste » : sceGxmDraw) ; hachage des
  sommets 601 Kio par image (~2,7 ms) ;
- le fil de décodage passe encore ~12 ms par image dans les sous-listes
  statiques de la piste, même avec la piste native (empreinte des mots,
  tests de boîtes par morceau, morceaux non natifs : objets posés).
- PC (Compact) : par image ~130 morceaux natifs dessinés pour **~32 textures** ;
  dans un tronçon presque chaque morceau a sa texture ; la caméra est donnée
  par rapport à l'origine de chaque tronçon (vue différente par tronçon).

Piste regroupée (`merge_track.txt` / `_ab.txt`, coupée par défaut) : les
morceaux opaques non éclairés (pochoir « toujours ») sont mis une fois en
espace monde dans une réserve de sommets et dessinés en un appel par
matériau ; les ops d'état rencontrées pendant l'attente sont rejouées après.
PC : 117 morceaux -> 84 dessins (regroupement dans un tronçon seulement),
images à 1 niveau près sur 14-282 pixels. Prochaine étape : un repère commun
aux tronçons (attendu ~35-40 dessins au lieu de ~120 sur Compact).

Incidents :
- vita-elf-create plantait (corruption du tas) quand ses tables ne tenaient
  plus entre la fin du segment de code et le segment de données (aligné 64
  Kio) : 8 Kio de remplissage en fin de .rodata (ge_gl.cpp) ;
- **tex36 a fait planter la Vita** pendant la course de test : glBufferSubData
  de vitaGL recopie tout le tampon (6 Mio) s'il a servi récemment ; tex37
  écrit directement dans une mémoire vglMalloc. La Vita ne répondait plus
  (FTP et vitacompanion muets) : tex16 remise dès qu'elle répondra (script).

Suite de la nuit (PC, Compact) : regroupement **entre tronçons** (tex38/39) :
origine de chaque tronçon dans un espace commun (tronçons vus dans une même
passe reliés, union-find avec décalages, nœuds jamais libérés). ~174 morceaux
-> **~42 dessins** par image (au lieu de ~174). Captures : quelques pixels de
bord d'objets fins diffèrent (arrondi des sommets mis en espace monde sur le
CPU), invisible. Réserve 9 Mio : sur une longue course elle se remplit
(~toutes les 45 s) et tout le décor visible est reconverti d'un coup (à-coup
possible, à mesurer). Réserve en mémoire vitaGL USER_RW (vglAlloc). **Non
mesuré sur la Vita** (console injoignable depuis le plantage de tex36).

### Piste regroupée sur la Vita : trois échecs (2026-11-16 matin), Vita laissée de côté

Même course automatique (Tracks/B2/C1_V1, `merge_track_ab.txt`), tex16 remise
et vérifiée après chaque essai.

- **tex40** : dès le départ, ~1 s par image, piste non dessinée (342152
  conversions refusées). La réserve « RAM » de vitaGL n'a pas de tas sur
  cette console (son bloc mémoire n'a pas été créé : `vglAlloc(VGL_MEM_RAM)`
  rend toujours NULL). Chaque échec ouvrait une nouvelle époque : tous les
  tronçons reconstruits à chaque morceau.
- **tex41** (arrêt propre du regroupement sur échec, CDRAM d'abord) : plantage
  de l'appli. Cause (psp2dmp, vita-parse-core) : `vglMemFree(VGL_MEM_RAM)`
  dans mon message d'arrêt -> `sceClibMspaceMallocStats(NULL)`.
- **tex42** (message sans la réserve RAM, repli `vglForceAlloc`) :
  **GPUCRASH** au départ de la course, console éteinte. La réserve CDRAM a
  donc été obtenue, et un dessin regroupé fait lire au GPU une adresse
  invalide. Cause non trouvée. Écarté : indices u32 (vitaGL les gère), mémoire
  CDRAM non cachée (pas de vidage de cache nécessaire), index en scratch
  (même chemin que les dessins ordinaires). Bug réel trouvé en lisant
  vitaGL : `glDeleteBuffers` libère la mémoire enveloppée par
  `vglBufferData`, puis `vglFree` la libérait une 2e fois (au remplacement
  de la réserve seulement, donc pas la cause d'un plantage au départ).
  Corrigé (désenveloppée avant suppression).

Décision (utilisateur parti, console impossible à relancer à distance) : plus
d'essai du regroupement sur la Vita sans l'utilisateur. Piste suivante pour le
GPUCRASH : une course avec `merge_track_ab.txt` + trace GL de la 1re image
regroupée (adresses arena, nombre d'indices, max index par groupe) écrite
**avant** le premier `glDrawElements` regroupé.

### Piste regroupée sur la Vita : elle tourne (tex43/44), mais elle est plus lente (2026-11-16)

Deux causes trouvées dans vitaGL, propres à la Vita (le PC les acceptait) :
- **tex42 GPUCRASH** : vitaGL règle la source d'indice de chaque flux de sommets
  sur 16 bits (`custom_shaders.c`, sans `INDICES_SPEEDHACK`). Des indices 32 bits
  au-delà de 65535 sont donc mal lus. Correction tex43 : réserve découpée en pages
  de 64 Ki sommets, indices 16 bits depuis le début de la page. Captures PC
  identiques à l'octet près.
- **tex43 plus lente côté GPU** : quand les attributs partagent un tampon, vitaGL
  range leur décalage dans le champ GXM `offset` de 16 bits. Le décalage de page
  (1,5 Mio et plus) était tronqué, et les pages 1+ dessinaient de faux sommets.
  Correction tex44 : un tampon enveloppé par page.

Mesure tex44, course B2/C1_V1, A/B par fenêtre de 300 images, fenêtres
comparables (3000 actif, 3300 inactif) :

| | inactif (3300) | actif (3000) |
|---|---|---|
| morceaux de piste -> dessins | 468 dessins GL | 280 morceaux -> 114 dessins (314 dessins GL) |
| envoi sommets/indices (ms) | 8.5 | 3.5 |
| appels de dessin et état (ms) | 9.8 | 4.4 |
| autres ops (ms) | 4.4 | **12.0** |
| present, attente GPU (ms) | 3.4 | **11.1** |
| fil GL occupé (ms) | 26.1 | 31.2 |
| **image (ms)** | **26.2** | **31.4** |

Le CPU du fil GL gagne ~10 ms sur les dessins, mais en perd ~7.6 en « autres
ops » (empreinte des sommets source de chaque dessin regroupé, à chaque image,
plus le rejeu de l'état des groupes). Et l'attente du GPU passe de 3.4 à 11.1 ms,
cause non trouvée : même nombre de dessins GPU, mêmes textures, pas de
recharge de profondeur. **Perte de ~5 ms : reste désactivé** (règle du brief).
tex43 donnait 34.8 contre 25.7 ms (pages fausses).

Pistes si on y revient : (1) n'empreinter les sommets source qu'une image sur
N ; (2) trouver le coût GPU (sommets float 24 o en CDRAM au lieu des formats
courts d'origine ? ordre des dessins ? sonde GPU `GPU probe mode`).

### tex45/tex46 : d'où vient la perte du regroupement (2026-11-16)

Même course, A/B par fenêtre de 300 images (les fenêtres d'une même course
ne passent pas au même endroit : comparer actif et inactif voisins).

- **tex45** (empreinte allégée : sonde à chaque image, empreinte complète 1
  image sur 32) : « autres ops » toujours 9.5-10.2 ms en actif (contre ~4.5).
  L'empreinte n'était **pas** la cause du surcoût CPU.
- **tex45 + `merge_nodraw.txt`** (tout le regroupement sauf le glDrawElements
  final) : l'attente du GPU retombe à 1.1-4.1 ms en actif, contre 12.9-16.7
  avec le dessin. **Ce sont les dessins regroupés eux-mêmes qui coûtent ~10 ms
  au GPU**, pour les mêmes triangles.
- Sur PC (même course) : 60 % des triangles regroupés utilisent un shader
  avec test alpha (discard). Hypothèse : l'ordre de dessin compte pour la
  suppression des faces cachées avec discard. **tex46** (matériaux discard
  laissés morceau par morceau) : attente GPU 13.0 ms en actif contre 3.2 en
  inactif, image 35.2 contre 25.9 ms. **Hypothèse fausse** : le coût GPU reste
  sans discard. En plus, les morceaux discard intercalés forcent ~16 vidages
  par image (145 dessins de groupe au lieu de ~70).

Ce qui reste différent entre un dessin regroupé et le dessin d'origine :
sommets float 24 o dans une réserve CDRAM enveloppée (`vglBufferData`) au lieu
des tampons d'origine, très gros dessins (des milliers de triangles répartis sur
tout l'écran), indices 16 bits par page. Coût CPU en plus (~8 ms d'« autres
ops ») : rejeu complet de l'état de chaque groupe à chaque vidage, et
merge_piece. **Le regroupement reste désactivé** ; prochaine piste si on y
revient : un dessin regroupé d'essai avec les sommets dans la mémoire où
vitaGL met ses propres tampons (`glBufferData`), pour départager mémoire et
taille des dessins.
- **Rendu Vita vérifié** (tex46, `merge_track.txt`, 3 captures `shot.txt` en
  course, out/remote/tex46_shots3) : piste, barrières et cônes corrects. Ce ne
  sont pas des sommets ou des UV faux. (La voiture est restée à 0 km/h dans
  cette course : l'accélération automatique n'a pas pris.)
- **tex47 + `merge_ram.txt`** (réserve dans l'ordre de vitaGL pour ses tampons,
  0x8a383aa0, plus en CDRAM) : attente GPU 14.7 ms en actif contre 2.8 en
  inactif, image 36.9 contre 26.0 ms. **Ce n'est pas la mémoire.**
- Restent : la taille des dessins regroupés, ou un état GL hérité au moment du
  vidage différent de celui du dessin d'origine (culling, depth mask...)
  qui ne change pas l'image mais le travail du GPU.
- PC (`PSPRECOMP_BURNOUT_MERGE_STATE`) : l'état GL au moment des dessins
  regroupés est le même que celui des dessins des morceaux (test de profondeur,
  masque, LEQUAL, culling dans les mêmes proportions, pas de blend, couleur
  pleine). **Ce n'est pas un état hérité.**
- **tex48 + `merge_chunk.txt`** (dessins regroupés découpés en tranches de 3072
  indices, captures PC identiques) : attente GPU 12.6 ms en actif contre 3.6 en
  inactif, image 34.8 contre 25.9 ms. **Ce n'est pas la taille des dessins.**

Bilan : le regroupement économise ~10 ms de CPU sur les dessins, mais coûte
~9 ms d'attente GPU et ~10 ms d'« autres ops » CPU, deux causes non
identifiées (ni la mémoire, ni l'état, ni la taille des dessins, ni le
discard, ni l'empreinte). Le code reste en place, désactivé. Je n'irai pas plus
loin sans un outil de profilage GPU (Razor) ou une nouvelle idée.

## Rendu natif, étape 4 : pièces de voitures et objets posés (2026-11-16, consigne `CONSIGNE.md`)

Consigne de l'utilisateur (16/11) : tout rendre natif, dans l'ordre pièces de
voitures, objets posés, puis `passe_piste` au niveau du jeu ; ne pas s'arrêter
si une étape ne gagne rien (le fil GL borne), mesurer quand même chaque étape
pour voir une régression ou un plantage ; valider sur PC puis sur Vita avant
l'étape suivante.

**Maillages natifs** (`native_mesh_run`, ge_gl.cpp) : une liste de modèle qui
ne contient que des PRIM (pièces de voitures, objets posés : régions
0x092-0x09B), sommets statiques sans index, est décodée deux fois de la façon
habituelle ; si les deux donnent les mêmes sommets et triangles, ils sont
gardés comme `NativeMesh`. Ensuite chaque appel de la liste (même adresse de
sommets, même type) est **un seul dessin du maillage avec l'état courant** :
pas de lecture des PRIM, pas de copie des sommets ; le fil GL lie deux tampons
GPU faits une fois (pas d'envoi, pas d'empreinte). Les pièces avec os (0x14322)
sont gardées telles que dépliées par les os de leur conversion, dessinées tant
que les os sont les mêmes. Les sommets du modèle sont empreintés à chaque appel
(le décodage les lisait déjà) ; tout changement reconvertit. Libération dans
l'ordre des images (op `FreeMesh`).

- PC (course Compact, `PSPRECOMP_BURNOUT_NATIVE_MESH=1`) : **5 captures
  identiques à l'octet** ; ~140 appels par image en maillage natif (dont ~70
  avec os), ~8 900 sommets ; os changés ~0,5 appel par image. Il ne reste
  aucune liste « PRIM seules » décodée (`PSPRECOMP_BURNOUT_STATIC_STATS`).
- Vita **tex49** (`native_mesh_ab.txt`, course B2/C1_V1, mode 60, 960) :
  aucun plantage, 66-70 maillages par image (pas de pièces avec os sur cette
  course).

| fenêtre | maillages | image (ms) | présent (ms) | décodage : listes statiques + autres (ms) |
|---|---|---|---|---|
| 2700 | non | 32,0 | 13,1 | 8,1 + 6,9 (début de course) |
| 3000 | oui | 28,7 | 7,5 | 13,35 + 5,26 = 18,6 |
| 3300 | non | 26,0 | 2,6 | 12,25 + 7,54 = 19,8 |
| 3600 | oui | 25,3 | 4,9 | 12,77 + 5,03 = 17,8 |

Le fil de décodage gagne ~1-2 ms ; l'image ne bouge pas au-delà du bruit
(fil GL ~25-28 ms). **Pas de régression : actif par défaut dès tex50**
(`no_native_mesh.txt` le coupe). Journal `out/remote/tex49_mesh_ab.log`.

### `passe_piste` au niveau du jeu : où va son temps (PC, 2026-11-16)

Mesure PC (`PSPRECOMP_BURNOUT_TRACK_TIME` : temps hôte entre l'entrée de
`passe_piste` et son retour ; sondes `PSPRECOMP_BURNOUT_TRACK_PROBE`, images
fausses, chronos seulement), course Compact, 3 fenêtres :

| sonde | passe_piste (ms par appel) |
|---|---|
| aucune | 2,54 / 2,07 / 1,91 |
| 1 : aucune instance visible (0x08A40238 rend 0) | 0,13 / 0,12 / 0,09 |
| 2 : 0x08859B08 sautée (dessin des objets posés avec test de découpe) | 0,68 / 0,64 / 0,63 |
| 3 : 0x0885A4EC sautée (découpe des triangles) | 2,29 / 1,84 / 1,63 |
| 4 : 0x0884CA3C sautée (matrice d'instance) | 2,43 / 1,96 / 1,81 |

~95 % du temps de `passe_piste` est le travail par instance visible, dont
**~65 % dans 0x08859B08** : pour chaque objet posé près du bord de la vue, une
boucle sur tous ses sommets (~74 par appel) calcule un code de découpe
(position 16 bits en flottants, 10 plans, 10 bits) et liste les triangles de
la bande qui traversent les plans de garde (au plus 100, pour 0x0885A4EC).
`passe_piste` pèse ~20 % du code du jeu sur PC (~2 ms sur ~10-11 ms par image),
comme sur la Vita (~4,8 ms sur ~17, tex33).

**Boucle native** (`burnout_hook_08859F1C`, native_funcs.cpp ; crochet au
début du bloc 0x08859F1C de l'unité 0021, `patch_native.py` HOOKS) : les
itérations sont faites en C++, mêmes opérations flottantes dans le même ordre,
et le code du jeu fait la dernière (ou celle qui appellerait la découpe), avec
chaque registre, voie VFPU et mot de pile qu'il lit tels qu'il les aurait
laissés. Mode vérification PC (`PSPRECOMP_BURNOUT_NATIVE_CHECK`) : le résultat
hôte est calculé, défait, puis le code du jeu refait les mêmes itérations et
les états sont comparés (registres, 128 voies VFPU, pile, liste, compteur) :
**0 écart sur 32 768 passages** ; 5 captures identiques à l'octet.
`passe_piste` sur PC : 2,55 / 2,11 / 1,94 → **1,77 / 1,56 / 1,49 ms** (−22 %).
Reste dans 0x08859B08 ~0,6 ms (préchargement de chaque bande, chemin
0x08B6F0D8 qui recopie les sommets, 14 % des appels) + découpe ~0,23 ms.

Unités recopiées et patchées (non versionnées) : `out/overrides/pc` (corpus
`PSPRecomp/profiles/burnout/generated`) et `out/overrides/vita` (corpus
`PSPRecomp/out/gen_opt16`), listées dans `BURNOUT_GENERATED_OVERRIDES`
(0015, 0140, 0156, 0021 ; PC aussi 0018, 0143 pour les sondes).
- **Bande entière en natif** (`burnout_jump_08859D80`, nouveau type de
  crochet « saut » dans `patch_native.py` : la fonction hôte rend l'adresse où
  le code traduit reprend) : préchargement des deux premiers sommets, toutes
  les itérations, puis saut à 0x0885A108. Si un triangle devait être listé avec
  100 déjà présents (appel de la découpe), tout est défait et le jeu fait la
  bande. PC, mode vérification : **0 écart sur 32 768 bandes** (tous les
  registres entiers, flottants, VFPU, pile, liste) ; ~6,5 % des bandes
  laissées au jeu (liste pleine). Captures identiques à l'octet.
  `passe_piste` : 2,54 / 2,11 / 1,94 → **1,55 / 1,34 / 1,18 ms** (−40 %).
- **Vita tex50** (boucle seule, pas encore la bande entière ; deux courses
  B2/C1_V1 entières, natif toujours actif puis `no_native_clip.txt`, mêmes
  fenêtres) : image identique (3000 : 29,0 / 29,0 ; 3300 : 25,5 / 25,7 ;
  3600 : 25,6 / 25,6 ms) mais **`user_main` plus lent avec le natif** :
  17,9 / 18,0 / 17,8 contre 16,6 / 16,6 / 16,4 ms par image (cœur 0 88 %
  contre 82-83 %). **Régression du cœur 0** : sur la Vita, deux appels
  `raw_pointer` (non inlinés), `ldexp` et un `floor` en double par sommet
  coûtaient plus que le code traduit. Corrigé (un seul pointeur pour toute la
  bande, constante 2^-31, conversion directe pour les valeurs positives ; PC
  toujours 0 écart, captures identiques) et remesuré en tex51. Journaux
  `out/remote/tex50_clip_on.log`, `tex50_clip_off.log`.
- **Vita tex51-tex56 : la version native est plus lente que le code traduit.**
  - tex51 (bande entière) : `user_main` 20,4 contre 16,6 ms par image, mais
    ce compteur suit l'endroit où le fil du jeu attend (avec le natif il
    n'attend plus le décodeur dans le parcours des listes, 12,0 → 0,3 ms) :
    pas une mesure du travail.
  - tex52 (`native_check.txt`, mode vérification sur la Vita) : **0 écart sur
    65 536 bandes** ; les résultats sont exacts aussi sur la Vita.
  - tex53 (`track_time.txt` : chrono de `passe_piste` sur la Vita, A/B par
    fenêtre) : **4,5-4,7 ms (jeu) contre 7,4-7,7 ms (natif)** par appel.
  - tex56 (horloge système ~1 µs la lecture, étalonnée) : crochet ~3,7 ms par
    appel pour ~67 bandes : sauvegarde 9 µs, préchargement 17 µs par bande
    (accès `GuestMemory::load32/store32` non inlinés, octet par octet),
    ~2,7 µs par sommet dans la boucle. Le reste de `passe_piste` reste à
    ~4,6 ms : **sur la Vita, le code traduit (-O3) de cette boucle ne pesait
    presque rien** ; la répartition PC (sondes) ne vaut pas pour la Vita.
  - **Décision : natif de découpe coupé par défaut** (`native_clip.txt` /
    `PSPRECOMP_BURNOUT_NATIVE_CLIP` pour le remettre). Prochain pas : les
    mêmes sondes sur la Vita (`track_probe.txt`, 9 = sondes 0 à 4 tour à tour)
    pour trouver où vont les ~4,5 ms de `passe_piste` sur la Vita.
- **Sondes sur la Vita** (tex57, `track_probe.txt` = 9, mêmes sondes qu'au
  PC, une par fenêtre) : `passe_piste` 4,46 ms ; aucune instance visible
  0,62 ; 0x08859B08 sautée 2,04 ; découpe 0x0885A4EC sautée 3,67. Sur la
  Vita aussi **0x08859B08 pèse ~2,4 ms** (dont ~0,8 de découpe) : la cible
  est la bonne, c'était la version native qui était lente.
- **Bande native rapide** (tex58) : tout en variables locales depuis des
  pointeurs directs, rien d'écrit avant de savoir que la découpe n'est pas
  appelée, par sommet seulement les 10 tests et le code entier (somme exacte
  des poids puissances de 2), voies VFPU posées une fois depuis le dernier
  sommet. PC : 0 écart sur 32 768 bandes, captures identiques, crochet
  0,09 → 0,03 ms par image. Vita A/B : `passe_piste` 4,85 / 4,87 (natif)
  contre 4,70 / 4,57 ms (jeu).
- tex59 (tests de signe en entier au lieu de comparaisons flottantes) : 4,95 /
  4,94 contre 4,70 / 4,53 ms. Le crochet coûte encore ~15-19 µs par bande sur
  la Vita (~0,03 ms pour ~60 bandes sur PC) ; cause non trouvée (coût fixe
  par bande, pas par sommet). **Natif de découpe laissé coupé par défaut**
  (léger surcoût de ~0,2-0,4 ms par image sur le cœur 0).
- tex60 (calcul des 10 plans en NEON sur la Vita : 4 plans par opération,
  un transfert vers les entiers par sommet au lieu de 10 ; compte de sommets
  ajouté au chrono). Vita `native_check.txt` : **0 écart sur 65 536 bandes**
  (NEON exact). A/B : `passe_piste` 4,79 / 4,78 (natif) contre 4,66 / 4,52 ms
  (jeu) ; crochet 1,72 ms pour 100 bandes et 945 sommets (~9,5 sommets par
  bande, ~1,8 µs par sommet), **inchangé** : le calcul n'est pas le goulot.
  Mémoire du jeu = tableau ordinaire (en cache), `raw_pointer` léger. Hypothèse
  suivante : défauts de cache (code ou données) à chaque bande, testée en
  tex61 (`track_warm.txt` : chaque bande jouée deux fois du même état, la
  seconde chronométrée à part).
- tex61 (`track_warm.txt`) : seconde passe chaude 1,25-1,43 ms contre 1,50-1,68
  (froide) pour ~100 bandes : **pas un problème de cache** (-15 % seulement).
- **Cause trouvée (désassemblage de `strip_run`, objdump vitasdk)** : GCC
  traduit `vcltq_f32` (comparaison flottante NEON, non conforme IEEE sans
  -ffast-math) en une comparaison VFP `vcmpe` + `vmrs APSR_nzcv, fpscr` par
  voie ; chaque `vmrs` attend que le pipeline flottant du A9 se vide. Plus de
  40 `vmrs` dans la fonction (10 par sommet). La version tex59 (test de bits
  en entier après soustraction VFP) payait de même un transfert VFP → entier
  par plan. tex62 : test de signe sur les bits en NEON entier (`vcgtq_s32` /
  `vcleq_s32` : INT_MIN < bits <= bits de -inf, même règle exacte) ; il ne
  reste que 3 `vmrs` (contrôle des poids, une fois par bande).
  Vita tex62 : `native_check.txt` **0 écart sur 65 536 bandes** ; A/B
  `passe_piste` 4,58 / 4,56 (natif) contre 4,69 / 4,56 ms (jeu) : **à égalité,
  plus de surcoût**. Crochet ~13 µs par bande (~1,4 µs par sommet), encore
  bien au-dessus de ce que fait la boucle (~80 instructions par sommet). Le
  fil du jeu est seul sur le cœur 0 (émulation 37,5 %) et l'ARM tourne à
  444 MHz : le temps mesuré est du vrai calcul. tex63 : banc sur la Vita
  (`track_warm.txt`, 600 images après la première bande, 60 images) : chaque
  bande rejouée 20 fois à chaud, temps rangé par nombre de sommets, pour
  séparer coût fixe et coût par sommet. PC : ~0,09 µs fixe + ~0,02 µs par
  sommet, captures identiques.
  Vita tex63 (banc à chaud) : ~4 µs fixes par bande + ~0,55 µs par sommet
  (~245 cycles) : bande de 2 sommets 5,28 µs, 35 sommets 23,1 µs, 63 sommets
  51,2 µs. Le coût vient des registres débordés sur la pile et du mélange
  VFP/NEON dans une seule boucle.
- tex64 : `strip_run` réécrite en trois passes (1. codes des plans en NEON
  entier, 4 sommets à la fois ; 2. conversion des positions en tableaux
  séparés ; 3. passe des triangles en entiers seulement), état final écrit une
  fois à la fin. PC : **0 écart sur 32 768 bandes**, captures identiques.
  Vita : le test du 17/11 vers 0 h n'a pas pu tourner (pas d'écran titre, puis
  le FTP de la Vita ne répondait plus, même après redémarrage) ; à refaire.
  Reste désactivée par défaut (`native_clip.txt`).
- tex65 : découpe native 0x0885A4EC (Sutherland-Hodgman contre les 5 plans de
  garde, sortie en éventail dans la liste GE), portée registre par registre
  du code traduit. PC `native_check` : **0 écart sur 4 096 appels** (registres,
  VFPU, pile, zone de travail 0x08BC6E50, liste de sortie) ; captures
  identiques avec et sans. PC `passe_piste` 1,88 / 1,69 ms (natif) contre
  2,08 / 1,89 ms (jeu). Active par défaut (`no_native_clipper.txt` pour
  couper, `native_clipper_ab.txt` pour l'A/B). Vita : à mesurer (sonde 3 :
  la découpe coûtait ~0,8 ms dans `passe_piste`).
- tex66 : test de sphère natif 0x088591B8 (chaque instance visible de
  `passe_piste` : sphère englobante contre 5 plans de garde puis 5 plans de
  vue, limite de distance) **avec la reconstruction des plans 0x08858FD8**
  (drapeau 0x08B6F0D1 remis à 1 pour chaque instance : les 10 plans ramenés
  dans l'espace de l'instance et normalisés, tout en VFPU ; écrit en calcul
  flottant direct, dans l'ordre exact des aides VFPU traduites). PC
  `native_check` : **0 écart sur 16 384 appels** (registres, FPU, fcr31, 128
  voies VFPU, préfixes, pile des deux fonctions, plans, drapeau) ; captures
  identiques. PC `passe_piste` 2,12 / 1,63 / 1,45 ms (natif) contre 2,36 /
  1,89 / 1,70 (jeu), −0,25 ms. Actif par défaut (`no_native_sphere.txt` pour
  couper, `native_sphere_ab.txt` pour l'A/B ; chrono A/B commun avec la
  découpe, seaux 10/11). Vita : à mesurer.
  `vita-elf-create` replantait (fin du segment de code à 0x678 dans sa page) :
  `burnout_text_pad` du build de mesure +0xa00 (fin à 0x2b0).
- **Validation PC de l'ensemble** (17/11, bande native + découpe + sphère,
  contre `PSPRECOMP_BURNOUT_NO_NATIVE`) : course Compact (B2) et Silver Lake
  (US/C3_V1) : **captures identiques et même hachage final de la RAM du jeu**
  (ee5ce9484d0d7885, 3487800d5b6d2a65). `passe_piste` PC : Compact 3,16 /
  2,69 / 2,55 → 1,01 / 0,83 / 0,62 ms ; Silver Lake 2,8-3,1 → 0,6-0,9 ms.
- tex67 : chemin de copie natif de 0x08859B08 (bloc 0x0885A110, liste
  0x08B6F0D8, r22 != 0 : chaque sommet en int16 × 3,051851e-05, code des 10
  plans pondéré et sommé comme le VFPU, triangle entièrement dans les plans
  de garde recopié vers r22 par le `memcpy` du jeu (registres qu'il laisse
  reproduits), triangle à découper listé). Le jeu fait la dernière itération
  (bloc 0x0885A120) ; à un appel de la découpe (100 listés, jamais vu sur ce
  chemin au PC) le jeu reprend la main. PC `native_check` : **0 écart sur
  2 048 bandes** (Compact : 52 356 triangles recopiés, 128 792 sommets
  marqués) et 1 024 (Silver Lake) ; captures identiques, même hachage de RAM.
  PC `passe_piste` 1,72 / 1,40 / 1,33 ms (natif) contre 2,11 / 1,62 / 1,42.
  Actif par défaut (`no_native_copy.txt`, `native_copy_ab.txt`).
- Session plus longue (17/11, Compact jusqu'à la fin de la fenêtre du banc,
  vblank 5 671 ; bande + découpe + sphère + copie natives contre aucun
  natif) : **même hachage final de la RAM** (3b4175b89d88ad8f), pas de
  plantage.
- tex68 : état matériau natif 0x0884CA3C avec son appel de texture
  0x08A63984 (mots GE de texture, CLUT, niveaux de mip, culling, alpha,
  brouillard, éclairage, mélange ; chaque registre temporaire laissé par les
  deux fonctions reproduit ; un modèle au drapeau 0x200, alpha calculé par
  0x08A96310, reste au jeu). PC `native_check` : **0 écart sur 16 384 appels**
  (Compact) et 32 768 (Silver Lake) ; captures identiques, même hachage.
  PC `passe_piste` 1,67 / 1,34 / 1,31 ms (natif) contre 1,74 / 1,41 / 1,38.
  Actif par défaut (`no_native_material.txt`, `native_material_ab.txt`).
- **Bilan PC de l'étape 3 au 17/11 (tex68)** : bande (si `native_clip`) +
  découpe + sphère/plans + copie + matériau natifs contre
  `PSPRECOMP_BURNOUT_NO_NATIVE`, jusqu'au vblank 5 600 : captures identiques
  et même hachage de RAM (Compact 5689f2c6f9d5fb9a, Silver Lake
  29b32063bc099b45). `passe_piste` PC : Compact 2,27-3,18 → 0,43-0,56 ms,
  Silver Lake 2,77-3,14 → 0,43-0,54 ms (≈ −80 %). **Rien de tout cela n'a
  encore tourné sur la Vita** (FTP de la Vita tombé dans la nuit) : série
  prête (vérification puis A/B pièce par pièce).
- **Vita tex68** (17/11 matin, après redémarrage de la console à la main) :
  `native_check.txt` (bande + découpe + sphère + copie + matériau) : **0 écart**
  partout (bande 16 384, découpe 2 048, sphère 4 096, copie 256 bandes,
  matériau 4 096), pas de plantage, tex16 remis et vérifié après chaque essai.
  A/B `track_time.txt` (`passe_piste`, ms par appel, fenêtre jeu / natif ;
  les autres pièces actives) : découpe 6,17 / 5,96 contre **7,32 / 7,28** ;
  matériau 6,29 / 6,22 contre **7,35 / 7,24** ; sphère 7,35 / 7,09 contre
  7,33 / 7,28 ; copie 7,39 / 7,22 contre 7,36 / 7,29 ; bande tex64 (`native_clip`)
  7,60 / 7,34 (jeu) contre **7,05 / 7,03** (native). **Régression** : sur la
  Vita la découpe native coûte ~+1,2 ms et le matériau natif ~+1 ms (avant
  tex65 : ~4,6 ms) alors qu'au PC ils gagnent ; la bande tex64 gagne
  ~0,3-0,5 ms (première fois que la bande native gagne sur la Vita). Cause
  cherchée en tex69 (temps par appel, natif et jeu, de chaque pièce).
- Bande native (tex64, trois passes) **active par défaut** (Vita : gain
  0,3-0,5 ms en tex68, exacte ; `no_native_clip.txt` pour la couper ; PC
  `PSPRECOMP_BURNOUT_NATIVE_CLIP=0`). PC : captures et hachage de RAM
  identiques à aucun natif (ee5ce9484d0d7885), `passe_piste` 0,44-0,48 ms.
- **Vita tex69** : visibilité native 0x08A40238 exacte (0 écart / 8 192),
  toutes les pièces 0 écart. Temps par appel (deux lectures d'horloge
  comprises, ~7 µs chacune sur la Vita) : découpe 176 µs natif contre 78 jeu ;
  matériau 47 contre 16 ; visibilité 14,2 contre 15. **Cause** : la liste GE
  (s5) est écrite par le miroir non caché 0x48xxxxxx ; l'accès rapide des
  natifs (`ClipperRam`) n'acceptait que 0x08xxxxxx, donc chaque mot de la
  liste passait par `GuestMemory::store32` (lecture octet par octet, contrôle
  de surveillance, quatre résolutions d'adresse). tex70 : adresses repliées
  comme `GuestMemory::canonical` (`& 0x1FFFFFFF`), `memmove` de la copie
  aussi. PC : 0 écart partout, captures et hachage identiques ; temps par
  appel PC matériau 1,05 → 0,42 µs, découpe 4,5 → 2,4 µs. Mesure par pièce
  séparée (`part_time.txt`), l'horloge faussant le total de `passe_piste`.
- **Vita tex70** (repli des miroirs) : 0 écart partout. `passe_piste` :
  **4,52-4,54 ms avec tous les natifs contre 5,50-5,71 ms sans aucun**
  (`no_native.txt`), ≈ −1,1 ms (−20 %) : régression de tex65-tex69
  corrigée. Par appel (horloge ~14 µs comprise) : découpe 88 µs natif contre
  83 jeu (encore plus lente) ; matériau 15,3 contre 16,4 ; visibilité 13,9
  contre 15,4.
- tex71 : comparaisons flottantes remplacées par des tests sur les bits dans
  la découpe (code des arêtes, poids 1 et 2 sans somme flottante ni floor),
  `clip_mul` (inf × 0), la sphère (`flt`/`fle`, `vsqrt` sans errno) et le code
  de la copie (troncature directe quand 0 ≤ total < 2^24), troncature
  `trunc.w.s` avec test NaN sur les bits. `vmrs` (vidage du pipeline
  flottant du A9) : découpe 25 → 3, sphère 40 → 1, copie 9 → 3, matériau 0.
  PC : 0 écart partout, captures et hachage identiques.
- **Vita tex71** : 0 écart partout. `passe_piste` **4,36-4,44 ms (tous les
  natifs) contre 5,47-5,65 ms (aucun)**, ≈ −1,2 ms (−22 %) ; −0,13 ms par
  rapport à tex70. Par appel (horloge comprise) : découpe 82-83 µs natif =
  jeu (88 avant) ; matériau 15,7 contre 16,2 ; visibilité 14,5 contre 15,9.
- **Vita tex71 sondes** (`passe_piste` 4,39 ms) : aucune instance visible
  0,63 ms ; 0x08859B08 sautée 2,12 (le dessin des objets coupés pèse ~2,27 ms
  dont bande ~0,95 et découpe 0,84) ; découpe sautée 3,55 ; matériau sauté 4,13.
  Reste ~1,2 ms par instance hors matériau (visibilité, sphère, appels
  d'état).
- **Vita tex73** (découpe : voies VFPU en copie locale) : 0 écart ; découpe
  74,9 µs par appel (83 avant), 3,4 triangles par appel ; `passe_piste`
  4,27-4,38 ms contre 5,52-5,76 ms sans natif. Sondes « fonction sautée »
  (0x08855BA0, 0x08855E5C…) trop bruitées (le travail en aval change).
- tex74 : temps par appel des fonctions appelées par `passe_piste` (entrée
  et retours dans `passe_piste`). PC : 0x08855E5C 3,2 µs (22 appels),
  0x08855C58 1,2 µs (27), 0x08855BA0 0,6 µs (27), 0x088586C4 0,7 µs (15),
  0x0884C8C8 0,7 µs (3), 0x08859B08 6,8 µs (22).
- **Vita tex74/tex75** (temps par appel, `part_time.txt`) : **une lecture
  d'horloge coûte 6,5 µs sur la Vita** (étalonnage tex75) ; chaque mesure
  porte ~6,5 µs de surcoût. Une fois ôté : 0x08855C58 ~2,4 µs (40 appels par
  `passe_piste`), 0x08855BA0 ~2 µs (41), 0x08855E5C ~4,4 µs (36), 0x088586C4
  ~2,5 µs (15) : ~0,4 ms à eux tous ; visibilité native ~7 µs (67 appels,
  ~0,48 ms : 48 `vmrs` exécutés par appel dans le test de boîte) ; matériau
  ~9,5 µs (42, ~0,4 ms, sans `vmrs`) ; découpe ~67 µs (14 appels, 3,4
  triangles, ~0,94 ms) ; 0x08859B08 entière ~68 µs (35 appels). Le chrono
  de la bande (2 lectures par bande, ~100 bandes) gonflait `passe_piste` de
  ~0,65 ms dans les mesures `track_time` des natifs (tex70-tex73) : le gain
  réel est plus grand que noté.
- tex76 : test de boîte sur les bits (plus de `vmrs`), chrono de la bande
  seulement avec `part_time.txt`, banc de la découpe sur la Vita
  (`clipper_bench.txt` : premier passage froid, 20 passages chauds). PC :
  0 écart, captures et hachage identiques.
- Constat (17/11, pour plus tard, hors étape 3) : le binaire Vita contient
  ~6 250 `vmrs` (vidage du pipeline flottant du A9 après une comparaison
  flottante), dont ~5 630 dans le code du jeu traduit (comparaisons `c.cond.s`
  et aides VFPU) et 37 dans `burnout::gl::flush()` (fil GL, étape 4). Un
  générateur qui teste les signes sur les bits pourrait alléger tout le cœur 0.
- tex77 (en préparation) : matrice monde-vue native 0x08855C58 / 0x08855E5C
  (vue × monde au VFPU quand le drapeau 0x08B6EEF0 est à 0, matrice WORLD
  dans la liste GE ou copie vers 0x08BC68F0 et drapeau 0x08B6F0D1) et
  setter de matrice 0x08855BA0 (genres 1 et 2) ; chaque registre, voie VFPU,
  préfixe, cadre de pile et écriture mémoire reproduits. PC `native_check` :
  **0 écart sur 65 536 appels** (Compact), 0 sur Silver Lake ; captures et
  hachage de RAM identiques (Compact ee5ce9484d0d7885, Silver Lake
  333faf24a05ebda8). Vita `no_native_worldview.txt` pour couper.
- **Vita tex76** : 0 écart partout. `passe_piste` (sans chrono de bande)
  **4,22-4,35 ms contre 5,52-5,75 ms sans natif**. Le chrono de bande ne
  faussait donc presque pas les mesures précédentes (l'étalonnage 6,5 µs
  par lecture, fait en boucle serrée, surestime le coût dans le code).
  Test de boîte sur les bits : sans effet visible (visibilité ~15 µs par
  appel, chrono compris). Banc de la découpe : **froid 67 µs, chaud 55 µs
  par appel (3,2 triangles)**, chrono ôté : ~17 µs par triangle même à
  chaud, du calcul et non des défauts de cache.
- tex77 : matrice monde-vue, setter et émetteur de matrice natifs, sommets
  de l'éventail de la découpe convertis une fois. PC : 0 écart partout
  (Compact, Silver Lake), captures et hachage identiques.
- **Vita tex77** : 0 écart partout (monde-vue 16 384 appels). Mais
  `passe_piste` **4,48-4,59 ms** contre 4,22-4,35 en tex76 (aucun natif :
  5,57-5,79) : **régression ~0,2 ms**. Monde-vue, setter et émetteur natifs
  ~1 µs plus lents par appel que le code du jeu (accès mémoire hors ligne,
  corrigé en tex78) ; cache des sommets de l'éventail plus lent (banc chaud
  63 µs contre 61,5 : la plupart des polygones restent des triangles, chaque
  sommet ne sert qu'une fois) : **cache annulé**.
- **Vita tex78** (aides toujours inlinées) : 0 écart. `passe_piste`
  4,43-4,52 ms (aucun natif 5,61-5,80) : toujours ~0,2 ms de plus que tex76.
  **Monde-vue / setter / émetteur natifs coupés par défaut**
  (`native_worldview.txt` pour les remettre) : sur la Vita ces fonctions
  courtes vont plus vite traduites. tex79 (cache de l'éventail annulé, RAM
  invitée lue une fois) et tex80 (monde-vue coupé) : construits, **pas encore
  passés sur la Vita** (la tâche qui devait enchaîner tex79 a été arrêtée
  par Claude Code, mémoire du PC trop basse).

## tex80 Vita (2026-11-17) — world-view natives off, fan cache reverted, guest_ram cache
- native_check: 0 mismatches (clipper, strip, clip loop, material, box, sphere, visibility, copy). No crash.
- passe_piste all natives 4.23-4.34 ms; no_native 5.57-5.78 ms (-1.35 ms). Back to the tex76 level; tex77/78 regression gone.
- part_time (clock included): clipper 77 us/call (3.4 tri), material 14.8, visibility 14.6, 08859B08 74.8 us (game, 2.62 ms/passe_piste).
- clipper bench: cold 75.7, warm 64 us/call (3.2 tri).
- Frame (60 fps mode, race): 25.3 ms/frame wall with or without natives (~39.5 fps). GL thread busy ~25 ms/frame bounds the frame: expected until step 4.

## tex81 Vita : sonde de transparence à Silver Lake (2026-11-17, demande de l'utilisateur)
Sonde `foliage_probe.txt` (commit 34197a5) : fenêtres de 300 images en boucle,
normal / sans feuillage (découpes à texture verte) / sans aucune découpe (test
alpha sans blend) / sans blend 3D. Piste native, maillages natifs et gabarits
coupés pendant la sonde (tous les dessins passent par le lot), donc CPU plus
chargé qu'en jeu normal. Silver Lake Éliminateur (US/C3_V2), mode 60, 960×544.
À partir de l'image ~5100 les chiffres se répètent d'un cycle à l'autre :
scène quasi immobile (voiture arrêtée), donc même caméra pour les 4 modes.

| mode (4 cycles, images 5100-9300) | image (ms) | attente GPU à la présentation (ms) | fil GL occupé (ms) |
|---|---|---|---|
| normal | 34.9-35.3 | 24.0-24.5 | 34.7-35.2 |
| sans feuillage | 30.3-31.0 | 20.0-20.3 | 30.2-30.9 |
| sans aucune découpe | 27.9-28.8 | 1.1-12.5 (surtout 1-5) | 14.7-24.0 |
| sans blend 3D | 32.4-32.6 | 22.0-22.1 | 31.9-32.1 |

Lecture : à Silver Lake le GPU borne l'image, et ce sont les découpes (test
alpha) qui lui coûtent : sans elles l'attente GPU passe de ~24 à ~1-5 ms et
l'image n'est plus bornée que par le décodage (cœur 1, ~27 ms ici sans la piste
native). Le feuillage repéré par la couleur n'en explique que ~4 ms : le reste
des découpes (arbres non verts, haies, grillages, barrières ?) est à identifier
(statistiques par texture sur PC). Le blend 3D coûte ~2.5 ms. À Airport
(course de test des étapes natives) l'attente GPU n'est que de 4-6 ms.

## tex82 : découpe (0x0885A4EC), lanes VFPU en variables locales (2026-11-17)
Les lanes du VFPU passaient par un tableau sur la pile (allers-retours de
tailles mélangées, copies mot à mot). Exact : PC native_check 0 écart sur
4096 appels, empreinte RAM ee5ce9484d0d7885 inchangée.
- Vita, banc de la découpe (Compact, même course) : tex80 64,0 → tex82 61,8
  µs par appel chaud, horloge (6,8 µs) comprise, soit ~57 → ~55 µs (-4 %).
- Travail mesuré sur PC par triangle listé : 13,4 arêtes, 3,6 coupures, 1
  éventail, 8,4 sommets produits. Chaque triangle listé est vraiment coupé :
  le coût (~17 µs par triangle sur la Vita, ~0,55 sur PC, rapport ~30 comme
  le reste du code) est du vrai travail, pas un défaut du code natif.

## tex83 Vita : tête 0x08859B08 native (2026-11-17)
Même course que tex82 (Compact), eboot tex83, `track_time.txt`.
- Contrôle (`native_check`) : tête 4096 appels, 0 écart, 0 laissé au jeu ;
  sphère, visibilité, copie, découpe, __umoddi3 : 0 écart.
- passe_piste, toutes natives : tex82 4,214 → tex83 4,235 ms par appel
  (300 appels) ; sans natives (`no_native.txt`) : 5,612 → 5,593 ms.
- Lecture : la tête native ne change rien de mesurable (+0,02 ms, dans le
  bruit). Pas de plantage ni d'écart de rendu : gardée (consigne native).

## tex84 Vita : boucle des instances de passe_piste native (0x08A356CC, 2026-11-17)
Même course (Compact), eboot tex84, `track_time.txt`, journaux dans out/remote.
- Contrôle (`native_check`) : tête, strip, boucle de coupe, copie, découpe,
  sphère, matériau, visibilité (et boîte), __udivdi3/__umoddi3 : 0 écart.
- passe_piste (300 appels) : toutes natives 4,381 ms ; sans la boucle native
  4,289 ms ; sans natives 5,587 ms (tex83 : 4,235 / 5,593).
- Lecture : la boucle native ne gagne rien (+0,05 à +0,09 ms, au bord du
  bruit) ; pas de plantage ni d'écart. Gardée (consigne native). Les appels
  vers les natives passent encore par le répartiteur du runtime : tex86 les
  branche en direct.

## tex86 Vita : appels directs vers les natives depuis la boucle (2026-11-18)
tex85 (0x08A352E8 entier natif) + visibilité, sphère et matériau appelés sans
le répartiteur du runtime. Même course (Compact), journaux out/remote/tex86_*.
- PC : empreintes ee5ce9484d0d7885 / 333faf24a05ebda8 et captures inchangées,
  0 écart.
- Vita contrôle : toutes natives 0 écart, pas de plantage.
- passe_piste (lots de 300 appels) : toutes natives 4,42-4,52 ms ; sans
  natives 5,57-5,78 ms (tex84 : 4,38 / 5,59). Image : 25,5 ms dans les deux
  cas (décodage 9,9 contre 10,2 ms, record 9,1 contre 9,8 ms).
- Lecture : pas de gain mesurable par rapport à tex84 (écart dans le bruit
  d'une course à l'autre), pas de régression. Gardé.

## tex87-88 Vita : world-view en appel direct, feuilles natives (2026-11-18)
tex87 : 0x08855BA0 / 0x08855C58 / 0x08855E5C / 0x088586C4 appelées en direct
depuis la boucle native (toujours derrière `native_worldview.txt`). tex88 :
feuilles 0x088596C4/D0, 0x0884C8C8, 0x0884C9C0 natives (`no_native_small.txt`).
PC : 0 écart (world-view 65 536 appels, feuilles 8 192), empreintes et
captures inchangées. Vita, même course (Compact), journaux out/remote/tex88_* :
- contrôle (world-view actif) : 0 écart partout, pas de plantage ;
- passe_piste : world-view actif 4,53-4,56 ms ; world-view coupé 4,46-4,48 ms ;
  world-view actif sans feuilles 4,54-4,57 ms. Image 25,2-25,4 ms partout.
- Lecture : world-view natif, même en appel direct, reste un peu plus lent
  (+0,07 ms, contre +0,2 ms en tex77/78) : il reste coupé par défaut. Les
  feuilles ne changent rien de mesurable : gardées.
- À vérifier : le contrôle Vita n'a affiché aucune ligne pour passe_piste
  entière ni pour les feuilles (sur PC oui). tex90 ajoute à la ligne [track]
  le compte de ce qui a tourné en natif pour le confirmer.

## tex89-90 Vita : balayage de liste 0x08A34F68 natif, compte des natives (2026-11-18)
tex89 : 0x08A34F68 natif (PC : `native_check` le refait après le code du
jeu, mots réécrits effacés d'abord : 0 écart ; empreintes et captures
inchangées). tex90 : la ligne [track] donne ce qui a tourné en natif.
Vita, Compact, journaux out/remote/tex90_* :
- toutes natives : passe_piste 4,47-4,49 ms ; 300 passe_piste sur 300 natives
  jusqu'à l'envoi de la liste GE, 6 feuilles natives par appel ;
- sans natives : 5,56-5,60 ms, rien de natif.
- Le contrôle Vita n'affichait pas passe_piste : la course de contrôle, lente,
  n'atteint pas le seuil d'affichage (256 appels), ce n'était pas une
  native absente.

## tex91 Vita : liste d'instances 0x08A19200 et dessin 0x08A345D0 natifs (2026-11-18)
Conversion mécanique du code traduit (tools/to_native.py). PC : empreintes et
captures inchangées, 300 listes sur 300 natives sur la course de PC (B2/C3).
Vita (épreuve rejouée par la sauvegarde : B2/C1), journaux out/remote/tex91_* :
- contrôle : 0 écart, pas de plantage ;
- passe_piste : toutes natives 4,45-4,46 ms ; sans instances natives
  4,43-4,44 ms ; sans natives 5,57-5,61 ms. Image 25,3-25,5 ms partout.
- Mais 0 liste d'instances sur B2/C1 : 0x08A19200 n'y est pas appelé. La
  native tex91 n'est donc pas encore passée sur la Vita ; il faut une course
  B2/C3 (première épreuve Compact du profil de test PC) pour la valider.

- Décision (2026-11-18, utilisateur) : tex91 gardé tel quel (exact sur PC,
  aucun plantage Vita), validation sur B2/C3 plus tard ; étape 3 close,
  passage à l'étape 4 (fil GL).

## tex92 Vita : front GE sur le cœur 3 par défaut (2026-11-18, étape 4)
Compact B2/C1, fps60, journaux out/remote/tex92_core3.log / tex92_core2.log :
- cœur 3 (défaut) : cœur 2 à 70-71 % (contre 90 % sur le cœur 2), fil GL
  69-70 % ; image 25,3-25,4 ms ; present 7,7-8,0 ms (le fil GL attend
  désormais l'image suivante) ; cœurs 0/1 82-83 %.
- cœur 2 (no_front_core3.txt) : cœur 2 à 90 % ; image 25,1-25,3 ms ;
  present 3,8-4,5 ms ; cœurs 0/1 83-84 %.
- Image inchangée (limitée par le jeu et le décodage, cœurs 0/1), aucune
  régression ni plantage ; le cœur 2 gagne ~20 % de marge. Copie de liste
  2,14 contre 1,53 ms/image côté jeu (comptée en interruptions 4,1 contre 2,8,
  « outside threads » 2,0 contre 3,4 : user_main reste à 16,4-16,5 ms).
- Les deux premiers essais n'ont rien mesuré : arrêt du test par manque de
  mémoire du PC, puis Vita restée bloquée (redémarrage forcé) ; tex92 seul
  démarre normalement.

## tex93-95 : empreintes des sommets calculées en avance sur le cœur 3 (2026-11-18/19, étape 4)
Fil d'aide (`probe_worker`, cœur 3) : en début d'image le fil GL liste ses
dessins de géométrie statique, le fil d'aide hache leurs sommets dans cet
ordre ; le dessin prend l'empreinte prête, sinon le fil GL hache comme avant.
Morceaux nouveaux ou déjà vus changer : toujours hachés au dessin. PC :
empreintes Compact ee5ce9484d0d7885 / Silver Lake 333faf24a05ebda8 et
captures inchangées ; ~85 % des empreintes viennent du fil d'aide.
- Vita tex93 (deux courses séparées) : non concluant, la course « avec »
  n'atteint pas de fenêtre de course stable (démarrage plus lent).
- Vita tex94 (A/B dans la même course, `probe_worker_ab.txt`, deux courses) :
  fil GL **72,0 / 72,2 % avec** contre **69,5 / 70,7 % sans** ; image
  identique (~25,2 ms). **Régression ~0,5 ms** malgré ~240 empreintes sur
  ~297 faites par le fil d'aide (cœur 3 : +8 %).
- Vita tex95 (chrono de la liste) : la liste coûte **2,63-2,67 ms/image**
  sur la Vita (0,02 ms sur PC) : parcourir les op des morceaux natifs
  rate le cache. Le hachage déplacé valait donc ~2,2 ms.
- tex96 : la liste de chaque tronçon natif est faite une fois (table par
  tronçon), recopiée par image. PC exact (Compact, Silver Lake). Vita en cours.
- Vita tex96 (A/B, deux courses) : fil GL **65,6 / 65,9 % avec** contre
  **70,2 / 70,6 % sans** (−1,2 ms) ; la liste coûte encore 0,72-0,76 ms.
- tex97 : le fil d'aide développe lui-même les tronçons (le fil GL ne passe
  que des jetons). Vita : 65,7 / 66,0 % contre 70,6 / 71,4 % ; la liste
  restante (parcours des op de l'image) coûte 0,59 ms.
- tex98 : le fil d'aide parcourt aussi les op de l'image ; le fil GL
  n'attend en fin d'image que si le fil d'aide les lit encore. Vita (A/B,
  deux courses) : **fil GL 63,6 / 63,3 % avec contre 70,8 / 69,8 % sans**
  (**−1,7 ms/image sur le cœur 2**), attente 0,00 ms, cœur 3 +9,8 %. Image
  inchangée (~25,6 ms : cœurs 0 et 1). PC exact. **Actif par défaut**
  (`no_probe_worker.txt` le coupe).

## tex99 : cache des dessins des tronçons natifs actif par défaut (2026-11-19, étape 4)
Idée rejetée en tex35 (le coût était le hachage des sommets, pas la
recherche) et retestée maintenant que ce hachage est sur le cœur 3.
Mesure détaillée tex98 (`gl_detail.txt`, chiffres gonflés par les chronos) :
« runs hash » 1,12 ms + recherche 0,71 ms par image sur le fil GL ; vitaGL
14,1 µs par dessin (dont 7,2 sceGxmDraw et scène), 469 dessins/image ;
côté décodage (cœur 1) : liaison des textures 3,5 ms/image dont empreintes
des textures 1,1 ms (364 Kio/image).
A/B `draw_cache_ab.txt` sur tex98, deux courses : fil GL **60,6 / 61,8 %
avec** contre **63,7 / 64,8 % sans** (−0,75 ms). PC exact (Compact,
Silver Lake). **Actif par défaut** (`no_draw_cache.txt` le coupe).

## tex100-101 : moteur maison, première brique — dessins directs GXM (2026-11-19, étape 4)
`vglDrawDirect` (correctif vitaGL, ajout seul) : un dessin depuis des tampons
GPU avec le programme, les textures, les uniformes et l'état courants, sans
les tableaux de sommets GL ; le programme de sommets est patché une fois par
disposition et gardé avec la géométrie. Sert aux morceaux de piste, objets
et maillages natifs (géométrie statique en tampons GPU).
- Vita tex100 (`gxm_direct.txt`) : aucun plantage, ~340 dessins directs par
  image, ~25 par GL. Captures (course arrêtée, même scène) contre la même
  version sans : seuls les éléments animés diffèrent (gyrophare, flamme du
  boost, chiffre du chrono, panneau clignotant) ; décor identique.
  `out/remote/tex100_{on,off,diff}_n.png`.
- A/B `gxm_direct_ab.txt`, deux courses : fil GL **61,0 / 60,3 % avec**
  contre **63,2 / 62,3 % sans** (−0,5 ms). **Actif par défaut dès tex101**
  (`no_gxm_direct.txt` le coupe).

## tex102 : moteur maison, deuxième brique — uniformes maison des dessins directs (2026-11-19, étape 4)
Pour les dessins directs, les tampons d'uniformes par défaut de chaque
programme sont tenus côté jeu (positions lues dans le programme GXM, F32 ou
F16 arrondi au plus proche pair comme vitaGL) et copiés tels quels dans le
tampon GXM du dessin : plus d'appels `glUniform*` pour ces dessins.
- Deux blocages de la Vita au démarrage pendant les essais (images 31 puis
  vidéo d'intro, FTP muet, redémarrage forcé). Non reproduits : démarrage de
  3 min tex101 puis tex102 normaux, puis le test complet sans incident. Le
  code tex102 ne s'exécute pas avant la course ; cause non trouvée, à
  surveiller. Les scripts de test abandonnent maintenant après 20 s sans
  réponse FTP (une lecture sans délai les avait bloqués toute la nuit).
- Vita : ~338 dessins directs/image, tous avec les uniformes maison.
  Captures contre tex100 sans dessins directs : seuls les éléments animés
  diffèrent (halo du gyrophare, flamme du boost, chrono).
- A/B `direct_uniforms_ab.txt`, deux courses : fil GL **61,5 / 61,9 % avec**
  contre **61,6 / 61,3 % sans** : neutre (pas de gain mesurable, pas de
  régression). Gardé **actif par défaut** comme brique du moteur maison
  (`no_direct_uniforms.txt` le coupe).

## tex103 : moteur maison, troisième brique — état GL tenu par le fil GL (2026-11-19, étape 4)
Recensement Vita (compteurs détaillés, `burnout-perf.log`) : sur ~1 500
changements d'état par image hors uniformes, ~1 030 redemandaient la valeur
déjà en place (profondeur, masque de couleur, découpe, stencil, 220 des 260
Enable) : les tronçons natifs renvoient tout leur état à chaque pièce.
Le fil GL garde sa copie de l'état (activations, mélange, profondeur, masque,
face avant, découpe, stencil) et saute l'appel vitaGL quand la valeur est
déjà là. Copie oubliée au début de l'image, à chaque changement de cible et
dans les fonctions qui posent l'état elles-mêmes (cibles, superpositions,
captures, cartes postales).
- PC : 10 captures identiques à l'octet (Compact, Silver Lake), ~450-500
  appels sautés par image.
- Vita : ~805 appels sautés par image en course, aucun plantage. Captures :
  seuls les éléments animés diffèrent (la 2e a aussi un léger mouvement de
  caméra : contours fins partout, absents des deux autres).
- A/B `state_filter_ab.txt`, deux courses (fenêtres 3000 et 3600 avec) :
  image **24,1 / 24,1 ms avec** contre **25,5 / 25,4 ms sans** (fenêtre
  3300) ; attente « present » du décodage 4,0 contre 9,6 ms ; fil GL ~15,2
  contre ~16,1 ms par image (même % sur des images plus courtes).
  **Actif par défaut** (`no_state_filter.txt` le coupe).

## tex104 (mesure, non gardée) : priorité du sondage sur le cœur 3 (2026-11-19)
Bilan après tex103 (course Compact, fenêtre à 24,1 ms) : c'est le **cœur 0**
qui limite (89 % : `user_main` 16,9 ms, interruptions 4,3 ms = mise en file
des listes : attente du front GE 1,9 + prépasse 0,7 + copie 2,2 ; son ~2,3).
Le décodage (cœur 1) attend du travail ~27 % du temps, le fil GL ~8-24 %.
Hypothèse : le sondage de la géométrie (cœur 3) retarde la marche du front GE
(priorité 150), d'où l'attente de 1,9 ms. Mesure : le sondage tourne déjà en
priorité **191** (sous le front) ; A/B priorité 190 / défaut : attente 1,8 /
1,9 ms, image 24,1 / 24,1 ms dans les deux cas. **Hypothèse écartée**, code
retiré. (Le mixage SAS, priorité 80, passe lui devant le front sur ce cœur.)

## Cœur 0 : mélangeur natif remesuré, profil du code du jeu (2026-11-19)
- Mélangeur audio natif (tex34, `native_mix.txt`) remesuré maintenant que
  le cœur 0 borne l'image (tex103, deux courses, fenêtres 3300/3600) : SND
  1,4 → **1,2 ms/image**, `user_main` 17,0-17,2 (inchangé), image
  23,9-24,3 contre 24,1-24,2 ms : **pas de gain visible**, reste coupé.
- Profil Vita du code du jeu (`out/research/prof/mesure-profile.txt`, avec
  affichage) : 4 406 fonctions échantillonnées, les 50 premières ne font que
  **29,5 %** du temps du jeu. Pas de petit groupe de fonctions chaudes :
  réécrire les fonctions une à une rapporte peu. Rappel (perfe/perff) : le
  même code tourne en ~9 ms au banc et ~17 ms en course ; l'écart vient de la
  contention mémoire avec les autres cœurs, pas d'un travail en plus.

## tex105 : sondage de la géométrie (cœur 3) coupé par défaut (2026-11-19)
Courses longues désormais (`WAIT_S=130` : ~16 fenêtres stables par course
au lieu de 2 ; `vc.py` rend la main tout de suite et le journal était lu
~30 s après le départ).
- A/B `probe_worker_ab.txt` (tex103, 7 paires de fenêtres, Compact) : sans
  le sondage, image **~23,7 ms** contre **~24,1 ms** avec, `user_main` 16,6
  contre 16,9 ; chaque fenêtre sans est plus rapide que ses voisines avec. Le
  sondage relit les sommets (trafic mémoire) et ralentit le code du jeu sur
  le cœur 0, qui borne l'image depuis tex103. Le fil GL hache alors lui-même
  (68 contre 62 %, encore sous l'image). **Coupé par défaut sur la Vita**
  (`probe_worker.txt` le remet ; le PC garde son réglage).
- Confirmation tex105 (course longue suivante) : fenêtres 23,3-24,3 ms,
  moyenne ~23,85 ms.
- Copie des listes partagée entre cœurs 0 et 3 (`copy_split_ab.txt`, ajouté
  pour la mesure) : copie 2,24-2,38 ms avec contre 2,10-2,22 sans,
  `user_main` 16,54 ms dans les deux cas : la copie est bornée par la
  mémoire, le partage n'apporte plus rien. Réglage inchangé.

## tex106 (mesures) : d'où vient la contention mémoire du cœur 0 (2026-11-19)
Interrupteurs de mesure ajoutés (coupés par défaut) : `sas_core2.txt`
(mixage SAS sur le cœur 2), `decode_skip_ab.txt` (une fenêtre de 600 flips
sur deux : toutes les images sautées, rien d'enregistré ni de dessiné, le
décodage marche encore les listes), `draw_skip_ab.txt` (une fenêtre de 300
sur deux : le fil GL ne dessine pas, budget 1 ; les morceaux natifs passent
sans doute encore). Courses longues Compact.
- Mixage SAS sur le cœur 2 : image ~23,68 contre ~23,85 ms (référence
  tex105, autre course), interruptions 3,8 contre 4,5 mais attente du front
  inchangée : écart au niveau du bruit, pas retenu.
- **Images sautées** (`decode_skip_ab`) : cœur 1 ~50 %, cœur 2 ~2 % ;
  **`user_main` 16,6 → ~11,8 ms**, interruptions 4,3 → ~3,4.
- **Dessin GL coupé** (`draw_skip_ab`) : cœur 2 68 → 23 % ; `user_main`
  **16,5 → 15,2 ms**, interruptions 4,7 → 3,9.
- Lecture : le jeu perd ~4,8 ms par image à cause du travail des autres
  cœurs ; au moins ~1,3 ms viennent du dessin (fil GL + GPU), le reste
  (~3,5 ms) de l'enregistrement des dessins sur le cœur 1 (lectures des
  sommets, textures, palettes ; écritures des enregistrements).
- Suite (tex106) : référence sans interrupteur, course longue : fenêtres
  23,3-24,0 ms, `user_main` 16,0-16,7. Allocations nommées par fil
  (`core_load::name_of`) : le décodage alloue ~250 Kio/image, le front GE
  ~85 Kio/image (snapshots), le fil GL les libère. Taille réelle d'une image
  enregistrée (nouveau compteur « recorded frame ») : ops ~32 Kio, données
  ~100 Kio, snapshots ~40 Kio, blobs 0 : **ce que le décodage écrit est
  petit** ; son trafic vient de ce qu'il **lit** (listes, sommets, textures,
  palettes). Le réduire = décoder moins, c'est-à-dire produire davantage en
  natif (ce que la route fait déjà : ~290 morceaux par image).
- Ce que le cœur 1 décode encore : PC (`PSPRECOMP_BURNOUT_STATIC_STATS`,
  course Compact) : ~1 appel de sous-liste statique décodé par image (région
  0x096-0x097) ; les « sous-listes statiques 12,7 ms » du journal Vita
  comptent surtout le passage des tronçons natifs. Le reste du décodage
  (~480 lots, ~2 600 PRIM, ~60 000 sommets par image) vient des listes que
  le jeu construit à chaque image. **Prochain chantier** : les classer par
  producteur (voitures éclairées, ciel, ombres, effets, HUD…) et produire
  en natif les plus lourdes, pour que le cœur 1 lise moins de mémoire du jeu
  et ralentisse moins le cœur 0.

## Voitures natives (consigne « rien d'émulé », 2026-11-19) : recensement PC
`dessin_sous_objet` 0x08842A84 (analyse dans FONCTIONS.md), statistique PC
`PSPRECOMP_BURNOUT_SUBOBJ_STATS` (course Compact, par image en course) :
~77 appels ; ~54 chemin simple (CALL du modèle, déjà maillage natif) venant
de `dessin_objet` (ra 0x08843D8C) ; ~23 chemin à os (0x08B6B334 ≠ 0) venant
de 0x08842A3C, ~73 lots de 6 matrices d'os ; ~37 appels sur un objet à reflet
(objet+0x19). Les voitures font ~160 des ~480 lots que le cœur 1 traduit par
image (avec les passes de reflet).
- État GE hérité aux dessins des sous-objets (PC, `PSPRECOMP_BURNOUT_CAR_STATE`,
  formats 0x122/0x14322, ~61 dessins par image) : brouillard 1 valeur,
  projection quasi fixe, environnement de texture 2-3, mélange/alpha 14-70,
  éclairage ~2 valeurs par image en première mesure, mais en
  séparant le matériau (0x55, 0x58, 0x5F : 2 valeurs) des lumières : **les
  lumières prennent ~1 valeur par image** (298 sur 300 images : elles suivent
  la caméra, fixes pendant une image). Le rendu natif des voitures pourra
  prendre l'éclairage une fois par image.
  Détail (`[carlights]`) : entre deux dessins de sous-objets, seuls les
  registres **0x63, 0x64, 0x65** (direction de la lumière 0) changent,
  ~1 fois par image ; tout le reste de l'éclairage est constant pendant la
  course. Le shader natif des voitures n'a besoin que de ce vecteur par image
  (plus les constantes d'éclairage et le matériau).

## tex107 : voitures natives, première brique — marque des sous-objets (2026-11-19)
`dessin_sous_objet` (crochet natif, cœur 0) pose un NOP 0xCA7001 avant
chaque sous-objet ; le décodage ne réempreinte alors ni sa texture ni les
sommets de son modèle s'ils ont été vérifiés dans les 30 dernières images.
PC : ~77 marques par image, ~78 textures et ~75 modèles non réempreintés.
Vita (course longue, `car_marker_ab.txt`) : ~12-22 marques par image
seulement sur cette course ; image 23,2-24,3 ms sans alternance visible :
**pas de gain mesurable**, pas de plantage. Gardé actif (base des voitures
natives ; `no_car_marker.txt` le coupe). Rendu non vérifié (l'utilisateur
vérifie lui-même). Sur la Vita les voitures pèsent peu dans ce que le cœur 1
traduit sur cette course : le recensement des producteurs est à refaire
côté Vita avant les briques suivantes.
- Recensement Vita (tex107, compteur « flushed batches by vertex type »,
  Compact, par image) : ~210 lots décodés. **0x116 en place (sommets
  statiques) ~92 lots / ~12 500 sommets** (objets posés : chemin découpe de
  `passe_piste`, qui écrit encore des PRIM), 0x116 maillage natif 47 /
  ~2 300, 2D 0x80011E ~38 / ~2 000, voitures 0x122 maillage natif 19 /
  ~4 850, reste ~15. **Cible suivante : les objets posés** (les voitures ne
  sont que ~10 % des lots sur la Vita dans cette course).

## tex108-tex109 : sections de piste refusées à tort (2026-11-19)
Correction du recensement tex107 : les ~92 lots 0x116 en place sur la Vita ne
venaient **pas des objets posés** (la tête native de `0x08859B08` n'écrit
jamais d'en-tête direct : t2 = 0 ou chemin copie ; la marque 0xCA8001
essayée ne s'est jamais déclenchée, abandonnée), mais de **sections de piste
que la voie native refusait** :
- **tex108** : l'enregistrement d'un modèle croyait la section lectrice du
  monde de l'appelant dès qu'un vidage tombait entre le 0x3A 0 et la fin
  des 12 mots 0x3B d'une nouvelle matrice ; la section, appelée après un
  objet mobile, changeait d'empreinte à chaque image et était traduite à
  chaque image. Désormais, une fois le monde écrit en entier par la
  section, ses usages sont les siens. PC : 8,9-9,7 → 9,9-10,2 sections
  jouées sur 10,6. `no_world_complete.txt` coupe.
  **Piège mesuré** : le mode alterné (`world_complete_ab.txt`) cassait la
  voie native (deux traductions de part et d'autre d'une bascule diffèrent,
  un échec par section à chaque bascule, refus définitif après trois ;
  Vita : jouées 9 → 0, image 23,7 → 29 ms). Mode alterné retiré.
- **tex109** : les listes de décor sans BBOX (59-840 mots, jusqu'à 526 PRIM,
  leur propre monde, textures et états) n'étaient jamais éligibles ; elles
  sont jouées comme sections d'un seul morceau. PC : 10,9-11,1 sur 11,6,
  captures identiques à l'octet. `no_track_unboxed.txt` coupe.
- Essayé et abandonné : remplacer la variante la plus ancienne quand une
  section a 8 variantes (plus utile après tex108, plus de mémoire).
- **Vita, course longue tex109 (défauts)** : sections jouées **11,6 sur 12**
  (avant 8,8 sur 11) ; lots 0x116 en place **92 → 27-31** par image ;
  **charge du cœur 1 85 % → 62-65 %** ; image **22,8-23,5 ms** (référence
  23,2-24,3) : gain ~0,5 ms, le cœur 0 reste la limite (~89 %, user_main
  ~16,2 ms, interruptions ~4,4 ms). Pas de plantage.

## Mesures GPU après tex109 : part du GPU dans la contention du cœur 0 (2026-11-19)
Courses longues Compact, tex109 :
- **480×272 forcé** (`0.0.83-perfo480`, mesure seulement : on garde 960) :
  image **~20,1 ms** contre ~23,2 ; `user_main` 14,3 contre 16,2 ;
  interruptions 3,7 contre 4,4. Le travail du GPU en 960 coûte ~3 ms au cœur
  0 (bande passante mémoire).
- `no_fxaa.txt` (anti-crénelage léger coupé) : ~23,0 ms : négligeable.
- `offscreen_1x.txt` (tampons d'effets étroits en 1x) : **~22,2 ms** (-1 ms),
  `user_main` ~15,7. Baisse de qualité des effets : option déjà proposée
  dans le menu de démarrage, **défaut inchangé** (décision de l'utilisateur).
- Scènes vitaGL par image : 1024×544 (image du jeu), 128×544 (tampon
  d'effet), 960×544 (présentation) ; aucune recharge de profondeur ; la
  profondeur n'est ni chargée ni stockée (patch vitaGL `depth_keep`).
- **tex110 (mesure)** : attente du front GE par le cœur 0 coupée en deux,
  course longue : **~1,0 ms avant d'accepter une liste** (la marche de la
  liste précédente, 4,5-6,8 ms sur le cœur 3, n'est pas finie ; une seule
  liste par image) + **~0,7 ms pour l'autre moitié de la copie** (cœur 3,
  derrière le mixage SAS). Prépasse 0,7-0,8, copie 2,0 ms (attente
  comprise). Image 23,1-23,4 ms. Le partage de la copie ne gagne rien
  (déjà mesuré tex105).

## tex111 : modèles natifs échantillonnés entre deux hachages complets (2026-11-19)
Les sommets d'un modèle natif vérifié (mémoire statique) étaient hachés en
entier à chaque appel ; désormais une fois toutes les 32 images (étalé par
modèle) et trois échantillons de 64 octets entre deux. PC : 74 des 142
dessins de modèles par image échantillonnés seulement, captures identiques.
Vita (course longue) : 53 des 66 appels échantillonnés ; décodage, partie
état 5,27 → 4,73 ms/image ; **image ~23,2 ms, inchangée** (`user_main`
~16,2). Pas de plantage, gardé (`no_mesh_probe.txt` coupe).
Lecture : alléger encore les lectures du cœur 1 ne déplace plus le cœur 0.
Budget du cœur 0 en course : jeu seul ~9 ms au banc, ~11,8 sans décodage ni
dessin (tex106), ~16,2 aujourd'hui ; plus interruptions ~4,4 (mise en file
des listes) et son ~2,3. Même sans aucune contention (~11,8 + 4,4 + 2,3 ≈
18,5 ms), le cœur 0 resterait au-dessus de 16,7 ms : le 60 i/s demande aussi
de sortir du cœur 0 la mise en file des listes (copie, prépasse, attente) et
le son, en plus du rendu natif (GPU ~3 ms de contention, fil GL).

## tex112-tex114 : la mise en file des listes sur le cœur 0 (2026-11-19)
- **tex112 (mesure, `rewrite_timing.txt`)** : le jeu réécrit la liste
  **dès 0,04 ms** après sa mise en file (~70 % des listes, ~1,5 Kio), puis
  ~3,5 Kio pendant la marche (~11 ms). Une copie différée sur un autre cœur
  serait fausse.
- **tex113 (mesure)** : la marche lit bien des octets déjà réécrits (des
  milliers de lectures par 300 listes ; la mesure ralentit la marche et
  grossit les chiffres, mais il y en a dès la première fenêtre). **La copie
  à la mise en file reste nécessaire.**
- **tex114 / tex114b** : copie faite par la marche de la prépasse (mot à
  mot, puis par blocs de 4 Kio derrière la marche). PC : copie identique au
  tampon, captures identiques. Vita : **prépasse + copie 2,9 ms** contre
  0,7 + 2,0 (moitié de la copie sur le cœur 3) ; interruptions 4,4 → 4,7 ms ;
  image ~23,3 ms. La copie est bornée par la mémoire, pas par la seconde
  lecture. **Régression légère : coupée par défaut** (`fused_copy.txt` la
  remet).

## tex116 : copie creuse de la liste à la mise en file (2026-11-19)
Composition d'une liste de course (PC) : ~320-395 Kio de tampon dont
**17-50 Kio de commandes** ; le reste, des blocs de données que la liste
saute (JUMP), remplis depuis leur début ; la marche n'en lit que ~120 Kio
(lus en préfixe dans ~93 % des blocs, la fin d'une grande réserve de
~280 Kio jamais lue). La prépasse note désormais chaque bloc et les
pointeurs VADDR/IADDR qui y mènent ; un bloc n'est copié que jusqu'au
dernier pointeur plus une marge (32 Kio, doublée après toute série où la
marche a lu dans un trou ; ces lectures vont à la mémoire du jeu et sont
comptées). PC : marge 8 Kio → lectures dans les trous, 16 Kio → aucune ;
~165 Kio copiés, captures identiques.
**Vita (course longue)** : ~117 Kio copiés, **0 lecture dans les trous**,
copie 2,0 → **0,65 ms**, interruptions 4,4 → **3,1 ms**, image **~23,2 →
~22,2 ms**, `user_main` ~16,0. Gardé (`no_sparse_copy.txt` coupe).
- **tex117 (mesure, `jobs4.txt`)** : une liste de plus en vol pour le
  décodage : image ~22,2 ms, attente du front ~1,1-1,3 ms avant chaque
  liste, inchangées. L'attente vient du rythme de présentation (affichage
  synchronisé sur la vblank), pas de la taille de la file. Interrupteur
  laissé coupé.
- **tex118** : la prépasse lit les mots par une fenêtre de 16 Kio (un appel
  `raw_pointer` par mot avant). PC 0,07 → 0,05 ms ; Vita prépasse
  ~0,85 ms inchangée, image ~22,2 ms : la prépasse sur la Vita n'est pas
  bornée par la lecture des mots (piste : les copies des sources des
  transferts de blocs qu'elle fait, ~4 par image). Gardé (sans effet de
  bord, captures PC identiques).
- **tex119** : copies des sources des transferts de blocs sans remplissage
  à zéro, `sceClibMemcpy`, chronométrées : **aucun transfert en course**
  (0 Kio/image), sans effet ; la prépasse coûte sa marche (mots tout juste
  écrits par le jeu, froids dans le cache).
- **tex120** : préchargement (PLD) 512 octets devant la marche de la
  prépasse : prépasse ~0,85 → ~0,78 ms, interruptions ~3,0 → ~2,9 ms, image
  ~22,2 ms (dans le bruit). Gardé.
- Bilan du cœur 0 après tex120 (course longue) : `user_main` ~16,0 ms,
  interruptions ~2,9 (attente du front ~1,2, prépasse ~0,8, copie ~0,6),
  son ~2,3 ; image **~22,2 ms**.

## tex121 (annulé) : sin/cos du VFPU en simple précision (2026-11-19)
Hypothèse de l'utilisateur : les sin/cos du code du jeu (libm en double,
choisie pour l'égalité PC/Vita) alourdissent le cœur 0. Version flottante
(polynômes Cephes, erreur max ~6e-8, mêmes bits PC/Vita), bibliothèque du
code généré recompilée pour la Vita (`out/vita-gen` ; piège : les builds
lient une bibliothèque précompilée, et `gen_opt16` a depuis reçu deux
unités du travail sur les tours, 45 et 51, reprises de l'ancienne
bibliothèque). **Vita, course longue : image ~22,3 ms, `user_main` ~16,1 :
aucun gain.** Annulé (retour au calcul exact et à la bibliothèque
d'origine, PC et Vita identiques).
- Vérifications du code généré (même jour) : `-O3`, NEON, flottants
  matériels ; accès mémoire du jeu par table (pas d'appel) ; accès au
  contexte ~8 % des instructions (`__restrict` ne change rien) ; MUL.S =
  une multiplication. Pas d'erreur de génération trouvée.
- Profil Vita 0.0.81 : les gros postes « inconnus » sont des fonctions
  système (attente de la sortie audio 18 %, de la vblank 13 %, mise en file
  GE 12 %, lectures 6 %, pauses 5 %) ; le code du jeu reste plat.

## tex122-123 : marques de pneus et particules en code natif (2026-11-19/20)
Passe des effets de `rendu_image` (la plus chère du cœur 0 sur PC). Les
fonctions du jeu sont converties mécaniquement en code hôte
(`tools/to_native.py`), mêmes mots, sommets et registres.
- **tex122** : marques de pneus `0x0884AB9C`. PC : 4 096+ appels vérifiés,
  0 écart ; passe des effets 8,0 → 4,9 Mcycles/image ; captures identiques.
  Vita : `no_native_skid.txt` coupe.
- **tex123** : particules `0x088486D8` (2 appels par système). Nouvelle
  vérification sur la RAM entière (contexte + RAM comparés au retour de
  l'appelant, 1 appel sur 64) : 0 écart. Passe des effets 4,53 → 2,79
  Mcycles/image ; captures identiques. Vita : `no_native_particles.txt`
  coupe. Build `eboot_tex123.bin` (non essayé sur la console, consigne du
  19/11 : l'utilisateur teste lui-même).

## tex124-125 : voitures en code natif (étape 1, 2026-11-20)
- **tex124** : `dessin_sous_objet` 0x08842A84 (929 instructions) en code
  hôte. Piège trouvé : quand la liste GE est pleine, la réserve de liste
  (0x08A63180) attend un sémaphore (`sceKernelWaitSema`), ce que le code
  hôte ne peut pas faire ; l'appel s'arrête là. Il faut alors laisser le
  code du jeu continuer depuis ce point (registres et pile sont ceux du
  jeu), surtout pas remettre le contexte d'avant (plantage au choix des
  voitures). Les particules (tex123) suivent la même règle désormais.
  PC : captures identiques ; passe des voitures 4,83 → 2,88 Mcycles/image ;
  vérification RAM entière 64+ appels, 0 écart (limite de l'outil : un
  appel vérifié qui envoie une liste fait l'appel système deux fois, la
  course s'arrête ensuite ; noté dans le code).
- **tex125** : toute la chaîne : `dessin_voiture` 0x088408A8,
  `dessin_objet` 0x088439BC, lots d'os 0x08842718, reflet 0x08841CE0,
  feuille de matrices VFPU 0x0884258C, qui s'appellent directement.
  Leçon : une fonction native qui appelle du code traduit par l'appel
  dynamique du runtime est plus lente que le code traduit (`dessin_objet`
  seule : +1 Mcycle dans la passe des effets) ; la chaîne entière gagne.
  PC : captures identiques ; passe des voitures 2,88 → **2,44** Mcycles
  (4,83 avant tex124) ; effets inchangés. Builds `eboot_tex124.bin`,
  `eboot_tex125.bin` (non essayés sur la console). Coupe :
  `no_native_subobj.txt`.
- **tex126** : les sept feuilles de la chaîne des voitures qui n'appellent
  rien (0x088402A8, 0x0884068C, 0x088423BC, 0x088423C4, 0x08842584,
  0x08A98BC0, 0x08841C34). PC : passe des voitures 2,44 → **1,35**
  Mcycles/image, captures identiques. Écartées : `pose_texture` 0x08A63048
  et 0x088426B8 (natives : voitures 2,4 → 4,0, effets 2,8 → 4,8 ; cause
  non trouvée : pas d'arrêt de chaîne, 65 536 appels 0 arrêt ; une vue
  mémoire partagée pour l'appel dynamique ne change rien) et 0x08A63180
  (test de réserve de liste : la course s'arrête quand la réserve attend
  son sémaphore). Sondes : sans `dessin_voiture` la passe tombe à 0,22,
  donc la chaîne native coûte encore ~1,1 Mcycles. Build `eboot_tex126.bin`.

## tex127 : effets en code natif (2026-11-20)
Sondes PC dans la passe des effets (2,80 Mcycles/image après tex123) :
`0x0884806C` en porte ~2,3 ; dessous `0x0884FEE0` ~0,7, `0x0884A62C` ~0,7,
marques de pneus ~0,7 (déjà natives), `0x08852844` ~0,56, particules ~0,3.
Les trois premières et leurs appelées (0x0884FE00, 0x0880CBE8, 0x088523E8,
0x08852308) passent en code hôte (`to_native.py` sait maintenant joindre une
fonction qui déborde sur l'unité suivante). PC : captures identiques ;
passe des effets 2,81 → **1,72** Mcycles/image. Coupe :
`no_native_fx.txt`. Build `eboot_tex127.bin` (non essayé sur la console).

## tex128 : passe 0x08A3717C en code natif (2026-11-20)
`0x08A27D0C` (travail CPU, ~20 mots GE, appelle aussi `dessin_voiture`) et
23 appelées converties récursivement. PC : captures identiques ; passe
0,99 → **0,42** Mcycles/image. Coupe : `no_native_tree.txt`. Build
`eboot_tex128.bin` (non essayé sur la console).
Bilan PC de la nuit (Mcycles/image) : effets 8,0 → 1,76, voitures 4,83 →
1,35, passe 0x08A3717C 0,99 → 0,42.

## tex129-135 : mesure sur Vita des étapes 122-128 (2026-11-20)
L'utilisateur voyait ~20 fps (Road Rage US, `fps60.txt`) ; natif coupé par
les fichiers : pareil. Mesure dans une même course :
- **tex129** `native_ab.txt` : les natifs 122-128 coupés une fenêtre de 300
  images sur deux (bascule notée dans le log). Course US de l'utilisateur :
  code du jeu ~29 ms natif actif contre ~23,5 coupé : **régression**.
- **tex130** `pass_time.txt` : chrono de chaque passe de rendu_image sur la
  Vita (ms murales, séparées actif / coupé). Course Compact (Airport, auto) :
  effets 1,61 / 1,01, voitures 0,71 / 0,41, 0x08A3717C 0,73 / 0,43 ms.
- **tex131** (recherche, retirée) : compteur des accès par le chemin vérifié :
  aucun, mais son seul ajout ralentit tous les natifs (piste 4,5 → 6,0) :
  l'appel hors ligne de secours de chaque accès force GCC à garder les
  registres du jeu dans `ctx`.
- **tex132** : `ClipperRam` passe par la table de pages du code généré sur
  la Vita (une lecture de table, ni test ni appel). Effets 1,37, voitures
  0,57, 0x08A3717C 0,60 ; piste 4,53 → 4,41.
- **tex133** : l'état A/B est un drapeau mis à jour aux marqueurs de passe
  (avant : 3 appels hors ligne par appel natif). Piste 4,10, 0x08A3717C 0,54,
  voitures 0,54, effets 1,37, toujours plus lents que le code traduit.
Cause : `to_native.py` part du corpus PC ; le corpus Vita (gen_opt16) est
déjà meilleur (quads d'un bloc, base partagée), donc la conversion
mécanique ne peut au mieux qu'égaler le code traduit sur la Vita. Le gain PC
venait de la lenteur du code PC traduit.
- **tex134-135** : particules, voitures, effets, arbre 0x08A27D0C et marques
  de pneus coupés par défaut sur la Vita (`native_X.txt` ou `native_ab.txt`
  les remettent ; PC inchangé). Compact : piste **4,08** (tex130 4,53),
  effets 1,00, voitures 0,39, 0x08A3717C 0,41 ms ; image ~22,3 ms, code du
  jeu ~15,6 ms. Les gains sur Vita viennent des natifs réécrits (piste
  NativeChunk, clipper à registres locaux), pas des conversions.

## tex136-137 : sous-objets voiture en enregistrements natifs, skinning GPU (2026-11-20)
`dessin_sous_objet` écrit à la main (`car_native.cpp`) pour le chemin simple
et les lots d'os (pas la passe de reflet) : à la place de BASE/VADDR/VTYPE,
des 72 mots d'os et du CALL ou PRIM du modèle, un seul NOP qui nomme un
`CarRecord`. Le décodeur dessine un maillage fait une fois depuis la mémoire
du jeu ; les lots d'os gardent leurs poids et sont skinnés par le GPU
(variante SKIN). Os calculés en natif, vérifiés égaux aux mots du jeu
(1,77 M valeurs, 0 différence).
- PC Compact : ~101 enregistrements/image (54 skinnés), 5 captures identiques
  à l'octet (coupé / actif).
- Vita (`car_records_ab.txt`, course Compact) : 6-18 enregistrements/image,
  0 skinné sur cette course ; image ~22,1-22,5 ms dans les deux fenêtres,
  code du jeu ~15,2-16,2 ms : pas de gain visible, pas de régression, pas de
  plantage. Coupe : `no_car_records.txt`.

## tex138-140 : reflet entre deux enregistrements, appel texture porté (2026-11-20)
- tex138-139 : la passe de reflet (0x08841CE0) est l'appel du jeu entre les
  deux enregistrements d'un sous-objet (chemin simple et lots d'os ; registres
  et pile du code traduit posés avant chaque appel du jeu pour qu'un arrêt lui
  rende la main). PC : plus aucun sous-objet laissé au code du jeu (77,4/image,
  153 enregistrements dont 92 skinnés) ; captures : 3 identiques, 2 avec 3 et
  1 pixels à 1 près (arrondi du skinning GPU).
- tex140 : l'appel texture 0x08A63048 (feuille, sans attente) porté ;
  vérifié sur PC (62k appels, 0 différence), captures identiques.
- Vita (Compact, 6-16 sous-objets/image) : image ~22,2-22,7 ms. Les A/B
  `car_records_ab.txt` donnent +0,3 ms pour l'actif, mais la phase inversée
  (`car_records_ba.txt`) donne -0,28 ms : c'est un artefact des fenêtres
  impaires, pas un coût. `user_main` est plus haut de ~0,25 ms quand c'est
  actif (dans les deux phases), compensé par l'attente du GE (-0,25) : image
  inchangée. Même écart sans le reflet (`car_no_reflect.txt`, 6 appels/image) :
  ce n'est pas le travail par appel ; cause non trouvée, notée.

## tex141 : dessin_objet natif, matrice monde en enregistrement (2026-11-20)
`dessin_objet` (0x088439BC) écrit à la main : sa feuille matrice 0x0884258C
portée (matrice de l'objet gardée en 0x08E3C6E0, direction de la lumière 0
en mots 0x5F/0x63-0x65), la matrice monde (S x objet) x vue passe au décodeur
en enregistrement au lieu de 0x3A + 12 mots 0x3B, les sous-objets appelés
directement. PC : 18 matrices monde/image, captures identiques. Vita
(`car_records_ba.txt`) : 10 matrices + 18 dessins/image, pas de plantage ;
image 22,27 ms actif / 22,34 coupé ; `user_main` +0,33 actif comme avant
(compensé par l'attente du GE). Coupe : `no_car_objects.txt`.

## tex142 : état des voitures dans les enregistrements, passe de reflet portée (2026-11-23)
Plus aucun mot GE écrit pour les voitures, à part le NOP de chaque
enregistrement. La texture (`pose_texture` porté), les états (test alpha,
mélange, écriture de profondeur, lumière 0, couleurs fixes) et la passe de
reflet 0x08841CE0, désormais portée (carte d'environnement, matrice de
texture (objet x vue) x carrosserie, mélange), voyagent dans l'enregistrement
sous forme de valeurs de registres. Le décodeur les pose avant le dessin
(enregistrement « State » pour l'état laissé après le dernier dessin).
Le code du jeu ne tourne plus pour les voitures, sauf dans les modes de
vérification PC.
- PC Compact : 199 enregistrements/image, ~2750 valeurs d'état/image ;
  reflet porté = jeu sur 20 224 appels (`PSPRECOMP_BURNOUT_CAR_REFLECT_CHECK`),
  texture = jeu sur 62 464 appels ; 5 captures identiques à l'octet à tex141.
- Vita : eboot `out/remote/eboot_tex142.bin` construit ; course non faite, la
  Vita ne répondait plus (ping OK, FTP 1337 et vitacompanion 1338 muets).
- Le décodeur garde son état sous forme de registres GE jusqu'au remplacement
  du fil GL (étape 4) : un shader voiture vitaGL serait jeté à ce moment-là.

## Étape 4 : moteur GXM maison, gxm_gl.cpp (2026-11-23, nuit)
Le sous-ensemble GL de `ge_gl.cpp` est réécrit directement sur GXM
(`gxm_gl.cpp`) : textures (mipmaps faites sur le CPU), cibles de rendu
(profondeur DF32M_S8), tampons, anneaux de mémoire temporaire, programmes
issus de notre traduction GLSL→Cg, ciseaux par le masque GXM, effacements par
quads, barrières de fin d'image. Nouvelle cible `eboot_gxm.bin` (sans vitaGL) :
elle se construit (`out/vita-tex/profiles/burnout/eboot_gxm.bin`, commit
77e7ac7). Captures PC identiques à l'octet à tex142.
- Relecture contre vitaGL : ordre des matrices identique (M * v -> mul(v, M),
  envoi brut), cadrage et culling identiques cas par cas ; corrigés : nombre
  de niveaux de mipmaps (0 lu comme 16), barrière de fin d'image toujours
  écrite, texture noire par défaut, anneaux temporaires repliables en VRAM.

### Premier essai Vita : eboot `0.0.83-gxm1` (`out/remote/eboot_gxm1.bin`)
- Démarre, intro, écran titre, dialogue de sauvegarde natif, menus, course
  Airport Terminal (poursuite) : image juste. HUD et voiture superposés au
  pixel près à la capture vitaGL (décalage 0) ; le décor diffère de ~2 px
  (balancement de la caméra entre les deux instants).
- Shaders : 51 variantes compilées au 1er lancement (~65 s), puis 18 ms
  chacune depuis le cache GXP.
- A/B même scène (course chargée, voiture à l'arrêt : le pilotage à distance
  n'a pas fait avancer la voiture, ni avec vitaGL ni avec GXM), mode 60
  (`fps60.txt` présent sur la Vita) :

| Version | ms/image (fenêtres de 300 images) | Fil GL occupé |
|---|---|---|
| tex142 (vitaGL) | 30,1 ; 26,9 | 30,0 ; 26,7 ms |
| gxm1 (GXM maison) | 16,8 ; 16,7 ; 17,3 ; 16,9 ; 16,9 ; 16,6 ; 17,2 ; 19,1 | 11,5 à 15,9 ms |

- Essai ✕ maintenu après l'intro (ab_gxm_cross) : toujours 0 km/h, chrono figé
  vers 2:45 ; même scène, 16,6 à 19,7 ms/image. Le pilotage à distance
  semble mettre le jeu en pause (vitaGL aussi) : outil à réparer.
- À faire : mesure en roulant (script de pilotage à réparer), autres circuits
  (Silver Lake), mode 30 normal, filtres Bonus et menus. eboot d'origine remis.

### Étape 4 — essai du joueur, Silver Lake (gxm1, mode 60, 2026-11-24)
Ressenti du joueur : ~45 i/s. Log `out/remote/user_sl/gxm.log` (fenêtres de 300 images, circuit C3_V1) :
- la plupart des fenêtres : 21,9-25,4 ms/image ; fil GL occupé 13-18 ms ; cœur 0 (code du jeu, user_main 17-19 ms/flip) à 87-92 % → le fil GL ne limite plus, c'est le code du jeu sur le cœur 0.
- deux fenêtres lourdes : 41,9 et 34,0 ms (fil GL 30,8 / 21,8 ms, attentes import 8EB9EC49 8-17 ms) → passages lourds en découpes (déjà connu : Silver Lake limité GPU par l'alpha-test).
- aucun plantage, pas de défaut d'image signalé.
- Correction (même jour) : les fenêtres lourdes (41,9 / 34,0 / 33,4 ms) contiennent les 4 compilations de variantes 52-55 faites en pleine course, 2,6-2,7 s chacune (pires images 5198 / 2479 / 2625 ms) = les « petits freezes » signalés. Ce n'est pas l'alpha-test. Hors compilations : 21,9-25,4 ms. Variantes maintenant en cache ; à faire : livrer le cache/la liste de variantes ou compiler hors du fil GL.

### Étape 4 — shaders livrés (gxm2, 2026-11-24)
- 4 variantes SKIN (voitures natives) relevées par les courses PC (mêmes clés que la Vita) + leurs 4 sœurs ajoutées à kKnownVariants (60 au total).
- Paires GXP lues dans app0:shd si absentes de ux0:data/burnout/shd (`original/shd`, 62 fichiers, 728 Kio, tirés de la Vita après compilation). Test Vita sans cache carte : 60 variantes chargées en ≤17 ms, aucune compilée, rien écrit sur ux0.
- libshacccg.suprx devenu facultatif (compile() refuse proprement) ; pas encore testé sans, et les filtres Bonus ne sont pas dans les paires livrées.
- À faire au passage au VPK GXM : empaqueter original/shd en shd/ ; régénérer le dossier à chaque changement des shaders ou du traducteur.
- PC : 5 captures identiques.

## Cœur 0 : décharger le son (recherche PC, 2026-11-24)
Ordre décidé avec l'utilisateur : alléger le cœur 0 d'abord (envoi des listes, son), voitures en direct ensuite.
- Fils son du jeu (PC `--verbose`) : `SND` 0x08A73C20 (prio 18), `SND_SAS` 0x08A738FC (prio 17), 7 × `SND ATRAC PACKET DECODER` 0x08A77894. Sur la Vita : SND 1,2-2,6 ms/flip, SND_SAS 0,7-1,3, ATRAC 0-2,2 (fenêtres de menus/musique).
- Appels système sur 200 vblanks de course (BURNOUT_TRACE_HLE) : SND = sceRtcGetCurrentTick, sceKernelGetThreadId, **sceKernelWaitSema/SignalSema** (1 paire par tour, verrou partagé avec user_main), sceAudioSetChannelDataLen, sceAudioOutputPannedBlocking ; SND_SAS = sceAudioOutputPannedBlocking seulement (+ __sceSasCore, déjà mixé hors cœur 0). Les ATRAC ne font rien en course.
- Boucle SND (Ghidra `out/ghidra/snd.c`, `snd2.c`) : crochets 0x08BB57A8/AC (prise/rendu du verrou), 0x08A72594, 0x08A7AA94, mixage 0x08A6DDF0 (0xAC ou 0x56 échantillons), 0x08A70DAC, 0x08A6D73C, 0x08A6DD8C, sortie audio bloquante, double tampon 0x08ED7380.
- Deux voies pour sortir SND/SND_SAS du cœur 0 :
  A. **fils invités en parallèle** (le code traduit de SND tourne tel quel sur le cœur 3) : le Runtime n'est pas réentrant (chain_depth_, compteurs de répartition, ordonnanceur coopératif, `k.current`) ; demande un second exécuteur et un sémaphore partagé entre fils hôtes ; touche runtime.hpp → recompiler toute la bibliothèque générée.
  B. **SND natif** (boucle de mixage réécrite, fil hôte sur le cœur 3) : ~7 fonctions de tête (~2,3 Kio de MIPS) + leurs appelés, le mélangeur VFPU natif de tex34 existe déjà ; même besoin d'un verrou partagé avec le sémaphore du jeu. Conforme à « ne rien émuler ».
  Gain attendu : ~2-4 ms de cœur 0 (SND + SND_SAS), à confirmer.
- En attente : mesure `walk_timing.txt` (0.0.83-gxm3) par l'utilisateur en course, pour l'attente de ~1,3-2,6 ms à l'envoi des listes.
- Taille de la voie B : arbre d'appels de SND sur 4 niveaux = 73 fonctions, ~13,8 Kio de MIPS (~3 400 instructions, stubs d'import compris) sans les pointeurs de fonctions : plusieurs jours de portage, et les conversions mécaniques (to_native) étaient plus lentes sur la Vita.
- Faisabilité de la voie A : GuestMemory garde un pointeur `ram_data_` (+ table `aot_pages_`) : un second Runtime « ouvrier » peut viser la même RAM ; l'état mutable des appels chaînés (chain_depth_, chain_context_invalidated_, dispatches_since_import_) est par Runtime ; à régler : `g_runtime_starvation_interval_fast` global (préemption), table HLE propre et sûre entre fils (heure, id du fil, sémaphore partagé, sortie audio). Estimation 1-2 jours, risque de plantage → demander à l'utilisateur.

- **Décision de LB (2026-11-24, 07h07) : voie B retenue** : SND (et SND_SAS) réécrits en natif, fil hôte hors du cœur 0, verrou partagé avec le sémaphore du jeu. Voie A écartée (risque de plantage). Même règles que CLAUDE.md : valider sur PC, puis sur Vita, mesurer chaque étape dans ce journal.
- 2026-11-24 soir, LB : « 1 ms pour le son, pas sûr que ça vaille le coup ». Relevé (gxm1, Silver Lake, fenêtres de course) : SND 1,1-1,3 + SND_SAS 0,6-0,9 = ~2 ms/image sur ~23. Voie B mise en attente, à rediscuter.

### Point des cœurs en course (gxm1, Silver Lake, fenêtres normales ~22-25 ms/image)
- Cœur 0, 87-92 % : `user_main` 15-19,5 ms, interruptions 2,5-3,9 (attente du front GE 1,3-2,6, prépasse 0,55-0,9, copie ~0,5), SND+SND_SAS ~2. Total ~23 ms : c'est lui qui fixe l'image.
- Cœur 1, 62-85 % : traduction des listes GE.
- Cœur 2, 52-65 % : fil GL (13-18 ms/image).
- Cœur 3, ~35-40 % : mixage SAS 11-15 %, front GE 12-13 %, décodage musique ~6 %, sortie audio ~2,5 %. De la place libre.
- Même sans son ni interruptions, `user_main` seul (~17,5) dépasse 16,7 ms : le 60 i/s passe par `user_main` (9 ms au banc, le reste = contention mémoire et code lent en course).

### Mesure walk_timing (gxm3, Silver Lake, mode 60, joueur, 2026-11-24 soir)
- 1re course du midi en mode 30 (`fps60.txt` absent) : listes 33,48 ms d'écart, marche 2-3 ms, attente du front ~0,1 ms. Non représentatif.
- Mode 60 (fps60.txt remis) : listes ~22-27 ms d'écart (~40 i/s), marche sur le cœur 3 ~3,5-5,5 ms (max 9-30), démarrée 0,2-0,4 ms après la mise en file ; flips 0,04-0,08 ms.
- Pourtant le cœur 0 attend encore 1,1-1,7 ms par liste (« before a list »), alors que la marche précédente est finie depuis longtemps. Cause probable : dans la même interruption vblank, le jeu appelle SetFrameBuf (flip posté au front) puis EnQueue ; l'attente « front inactif » attendait que le cœur 3 se réveille, traite le flip et réveille le cœur 0.
- Correctif gxm4 (e3ee86a) : la mise en file n'attend plus que les requêtes autres que les flips (marches, stalls, moitiés de copie). L'ordre FIFO garde le flip avant la liste. PC : 5 captures identiques. À mesurer sur la Vita (attendu : « before a list » ~0, interruptions -1 ms environ).
- Cœur 0 en course à 60 (gxm3) : user_main 17-22 ms, SND+SND_SAS ~2, interruptions 2,6-5,0 (EnQueue 2,1-4,8 dont attente 1,1-2,5, prépasse 0,55-1,5, copie ~0,55) ; charge 84-93 %. Cœur 1 57-89 %, cœur 2 49-79 % (fil GL 12-19 ms), cœur 3 ~35 % (SAS 9-16 %, front 12-17 %, musique ~6 %).
- Freezes signalés par le joueur pendant cette course (gxm3, mode 60) : flip 7219 1 750 ms, puis 7305 468 ms et 7310 295 ms, « game code », tous dans `sceAtracDecodeData` (6A8C3CD5 7,7 ms/flip dans cette fenêtre contre 0,1-1,5 ailleurs) avec un MP3 perso en cours (`1-14 All Systems Down`, 192 kbit/s, ~46 s avant sa fin, fichier propre). Cause exacte inconnue : attente du fil de décodage MP3 (cœur 3) ou décodage en ligne sur le cœur 0. gxm4 : trace des décodages > 30 ms (5acb548) et ~1,1 s de musique décodée d'avance au lieu de ~140 ms (3e4c096). PC : 5 captures identiques.
- gxm4 (7d415c9) : temps des records de voitures sur le fil de décodage dans la ligne « car records » (borne de ce que le dessin direct des voitures peut gagner). PC course Compact : 199 records/image, 0,24 ms sur ~0,5 ms de décodage+enregistrement (environ la moitié du fil sur PC). Valeur Vita attendue de la prochaine course du joueur.

### gxm4, essai du joueur (Silver Lake, mode 60, MP3 perso, 2026-11-24 soir)
- **Aucun freeze** ressenti. Log : un seul décodage MP3 > 30 ms (32 ms, sur le fil de décodage, cœur 3), aucun sur le cœur 0.
- Attente du front avant une liste **1,1-1,7 → 0,01-0,04 ms** ; EnQueue 2,1-4,8 → 1,1-2,0 ms ; interruptions 2,6-5,0 → 1,4-2,3 ms.
- Image 20-28 ms (même plage que gxm3, conduite différente) : le cœur 0 passe à 90-97 % (`user_main` 15-22 ms) ; le cœur 1 monte à 85-98 %.
- **Voitures sur le fil de décodage : 6,0-9,2 ms/image** (200-260 records, 165-213 dessins dont 130-170 avec os ; valeurs d'état ~1 ms). Décodage+enregistrement ~17-23 ms/image : les voitures en sont ~35-40 %. Le dessin direct des voitures devient utile (cœur 1 presque plein).

### Mémoire vidéo pour les anneaux de sommets (gxm4 + scratch_cdram.txt, 2026-11-24 soir)
Idée : les sommets/uniformes de chaque image (~5 Mo/image écrits par le fil GL, relus par le GPU) en CDRAM au lieu de la mémoire principale que partage le code du jeu. Deux courses du joueur, Silver Lake, mode 60 (log `out/remote/sc_main`, `out/remote/sc_cdram`) :
- mémoire principale : médianes `user_main` 18,9 ms, image 23,2 ms, fil GL 16,3 ms (17 fenêtres) ;
- mémoire vidéo : `user_main` 19,3, image 23,8, fil GL 17,1 (16 fenêtres).
**Aucun gain** (écart dans le bruit, plutôt défavorable). Le trafic GPU des sommets n'est pas ce qui ralentit le cœur 0. Interrupteur gardé, coupé par défaut. Ajout : `hold_cross.txt` (✕ tenu 20 s après le chargement de la course, courses de test sans joueur).

## Optimisation guidée par profil (PGO) du code généré, en cours (2026-11-24 soir)
- Instrumentation : `-fprofile-arcs -fprofile-info-section=gcov_info -fprofile-update=single` (le libgcov du kit Vita n'a pas les profileurs de valeurs : pas de `-fprofile-generate`). Écriture par `__gcov_info_to_gcda` dans ux0:data/pgo (NNNN.gcda + names.txt), chaque minute de course (`BURNOUT_PGO_GENERATE`).
- Dossiers : `out/vita-pgo-gen` (bibliothèque du code généré, gen_opt16, mêmes options que PSPRecomp/out/vita) et `out/vita-pgo` (eboot, bibliothèque `libburnout_generated_spliced.a` = la nôtre + unités 0045/0051 reprises de l'ancienne bibliothèque) ; données dans `out/pgo_data`, recopiées à côté des objets (`place_gcda.py`).
- Version de comptage sur la Vita : ~26-31 ms/image, pas de plantage ; 166 unités comptées sur ~1 min de Silver Lake (joueur).
- Compilation `-fprofile-use -fprofile-correction -fno-profile-values` lancée ; à mesurer contre la référence du soir (médianes `user_main` 18,9 ms, image 23,2 ms, `out/remote/sc_main`). L'eboot normal (gxm4) est remis sur la Vita en attendant.
- **Résultat PGO (joueur, Silver Lake, mode 60, `out/remote/pgo1`)** : `user_main` médiane 18,6 (moy. 18,4) contre 18,9 (18,9) ; image médiane 23,6 (moy. 22,9) contre 23,2 (23,6). Gain ≤ ~0,5 ms (3 %), dans le bruit. Pas gardé pour l'instant ; à refaire en toute fin (code figé), décision LB : cumuler les petits gains, cible acceptée Silver Lake ~55 i/s, autres circuits 60.
- Même log : dans les menus (vidéo de fond), décodage MP3 ~50 ms pour 2048 échantillons (lectures de la carte derrière celles du jeu), puis 1 035 ms en fin de morceau (gel). c07ade8 : MP3 lu en entier en mémoire par le fil de décodage (silence pendant la lecture du fichier). Eboot normal + ce correctif remis sur la Vita.

## Son du jeu en natif, voie B (décision LB confirmée le 2026-11-24 au soir)
Premier morceau : le fil `SND_SAS` (0x08A738FC, 440 octets, Ghidra `out/ghidra/snd.c`). Boucle : pour les 32 voix de 0x08ED7A9C (0x18 octets) dont l'octet +3 (drapeaux) est posé : hauteur = mot +0x14 (0 → 1 et volume coupé via 0x08A9CBD0 = SetVolume), drapeau 2 et mot +4 ≠ −1 → 0x08A72F70 (volumes calculés depuis 0x08ED7388.. et l'objet 0x08ED6CDC + i×0x90, puis SetVolume), SetPitch (0x08A9CC34), drapeau remis à 0 ; position +0xC += hauteur×0x100 bornée par +0x10 ; compteur +0 avancé jusqu'à 4. Puis `__sceSasCore` (0x08A9CA00) dans le tampon 0x08ED7A88[i], sortie bloquante canal 1 (0x08A9B95C), i ^= 1 ; fin quand 0x08ED7A98 ≠ 0.
Point dur : l'état SAS a aujourd'hui deux copies (ombre sur le fil d'émulation pour les drapeaux de fin et hauteurs d'enveloppe que le jeu relit, mixage réel sur le cœur 3, `sas_apply`/`set_state_only`). Un SND_SAS natif sur le cœur 3 doit devenir le seul propriétaire de l'état SAS, le jeu relisant l'état vivant (comme sur PSP où SND_SAS, priorité 17, préempte le jeu), et rythmer la sortie en temps réel.

## Nuit du 2026-11-24 au 25 (autonome, PC seulement) : 0.0.83-gxm5
Tout est dans `out/remote/eboot_gxm5.bin` (pas installé ; à tester par le joueur).
- **SND_SAS natif** (a717987) : le fil SND_SAS du jeu tourne sur l'hôte (cœur 3) ; un seul banc de voix SAS, sous `snd_native::g_mutex` pour tous les appels SAS du jeu ; grains rythmés par le temps émulé (publié à chaque `process_time`) × `audio::pace`. Ligne du log : « native SND_SAS x ms (n grains, other core) ». Coupe : `no_native_snd_sas.txt`. **Non vérifiable sur PC** : le corpus PC (`PSPRecomp/profiles/burnout/generated`) compile les stubs d'import de sceSasCore (0x08A9ED08…) comme de simples `jr ra` (module chargé à l'exécution) : sur PC `__sceSasInit` n'est jamais appelé, SND_SAS ne mixe rien, les vidages de son du PC sans tête sont silencieux (musique sans `music_ima` aussi). Le corpus Vita (gen_opt16) les répartit bien vers le HLE.
- **Mélangeur natif tex34 actif par défaut sur la Vita** (bb6965b ; mesuré en tex34 : SND 1,6 → 1,3 ms) ; `no_native_mix.txt` coupe.
- **Sortie audio** (1f8c258) : mise à l'échelle hors du verrou, copie directe au volume unité.
- **Records des voitures** (commit « records copiés selon leur genre ») : plus de mise à zéro ni de copie complète de ~560 octets par record (~220/image) côté jeu, lecture sur place côté décodage. PC : captures identiques.
- **Versions de test** : `shot.txt` surveillé par un fil à part (un `fopen` toutes les 30 lectures de manette coûtait ~0,2 ms/image en moyenne au cœur 0 dans les versions PERF : l'import 1F803938 à 0,18-0,24 ms/flip) ; une seule lecture de manette par image pour boutons, stick et sortie.
- **Mesure** : phases fines du flush (16 cible, 17 matrices, 18 éclairage, 19 uniformes, 20 états, 21 programme) et 22 records de voitures hors flush, dans « worker phases ».
- PC : 5 captures identiques à chaque étape.

### Résultat gxm5 sur la Vita (joueur, Silver Lake, mode 60, 2026-11-25 matin, `out/remote/gxm5/log.txt`)
- **Son OK** selon le joueur (effets et musique) : SND_SAS natif et mélangeur natif gardés.
- 14 fenêtres de course : image moy. **22,3 ms** (médiane ~21,9) contre 23,5 / 23,2 en gxm4 (`sc_main`) ; `user_main` moy. 18,4 (médiane ~18,3) contre 19,2 / 18,9 ; SND_SAS (0,7-0,8 ms) n'est plus sur le cœur 0 (natif sur le cœur 3 : 1,6-2,3 ms/flip là-bas, 3,6-4,3 grains). Soit ~1,2 ms d'image en moins (~42,5 → ~45 i/s), cumul son + records + manette.
- Cœur 0 toujours le limiteur (85-95 %) : `user_main` 18,4 + interruptions 1,7 + SND 1,0 + hors fils ~1.
- **Phases du fil de décodage** : 12 (attente d'un travail, fil libre) 7-36 % ; 0 (commandes) 17-21 % ; 22 (records de voitures hors flush) 1,6-11 % ; décodage des voitures 2,1-7,1 ms/image selon le nombre de voitures à l'écran.
- **Le cœur 0 attend le cœur 1 quand les voitures sont nombreuses** : « waited … ms/flip for the worker » 2,4-9,3 ms dans les fenêtres où le décodage des voitures passe 5,4-7,1 ms (0-1,4 ms quand il est sous 4,4 ms). Même tendance en gxm4 (jusqu'à 10,2 ms d'attente pour 10 ms de voitures). Le dessin direct des voitures réduit donc aussi le temps du cœur 0 dans les moments chargés.

### gxm6 / gxm6b : rejeu des « matériaux » de voitures (2026-11-25, abandonné)
Idée : un dessin de voiture dont les registres, la palette et l'état GL de départ ont déjà été vus rejoue les opérations d'état enregistrées alors (matrices, lumières, texture, os gardés en direct). PC : 5 captures identiques, ~125 dessins sur ~153 rejoués.
Vita (joueur, Silver Lake 60) :
- gxm6 : voitures transparentes (le rejeu dessinait dans l'ancien niveau de la résolution dynamique, invisible sur PC à résolution fixe), gels au chargement, décodage des voitures 7-15 ms/image contre 2-7 (gxm5), image 28-33 ms.
- gxm6b (niveau vérifié, rangement par état de départ) : la voiture du joueur disparaît par moments ; coût par record ~44 us contre ~31 us en gxm5 (9-11 ms/image pour ~210 records) ; image 24-25 ms contre ~22.
**Plus lent que le chemin complet sur la Vita** (recherche + comparaisons + texture et sommets en direct coûtent autant que ce qu'on évite) et pas fiable. Annulé (reverts), gxm5 remis sur la Vita.

### gxm7 : tranches d'os des voitures regroupées (2026-11-25, PC validé, Vita à tester)
Le jeu dessine un sous-objet avec os tranche par tranche (≤ 6 os chacune), et quand l'objet reflète : tranche, reflet, tranche, reflet… avec le même état à chaque fois. Désormais (car_native.cpp) : les tranches du sous-objet poussées à la suite sous un seul NOP (groupes de 8 au plus), puis le reflet une fois et ses bandes en groupe, puis l'état que laissait la dernière tranche. Décodage : un maillage par groupe, chaque sommet portant la première colonne d'os de sa tranche (octet de poids libre n° 6), u_bones à 144 vec4 ; un seul flush par groupe. Les calculs par sommet sont les mêmes ; seul l'ordre reflet/tranches suivantes change (reflet testé en profondeur sur sa tranche).
- PC : captures identiques (Compact 5/5, Silver Lake 4/4 en --dynamic-pin) ; Compact : 64 tranches → 11 dessins par image (153 → ~100 dessins de voitures).
- Vita attendu (Silver Lake : ~138 tranches avec os/image) : ~110 flushs de moins, ~2-3 ms de cœur 1 dans les moments chargés.
- Risque : nouveau shader SKIN (indice dynamique dans u_bones) compilé par la Vita au premier lancement (variantes connues : au démarrage). Coupe : no_car_groups.txt.

### Résultat gxm7 sur la Vita (joueur, Silver Lake 60, course ~2 min, 2026-11-25 soir, `out/remote/gxm7/log.txt`)
- Pas de plantage ; toutes les variantes de shaders compilées au démarrage (65, dont les nouveaux SKIN 3,7-3,8 s), aucune compilation en course ; un à-coup de 594 ms en fin de course (image 10008).
- Regroupement actif : 14-19 dessins fusionnés/image pour 80-115 tranches.
- 17 fenêtres de course (records ≥ 80/image) : image moy. **22,75 ms** contre 21,72 en gxm5 (mêmes critères) ; `user_main` 18-21 ms, cœur 0 96-97 % (toujours le limiteur).
- Cœur 1 : décodage des voitures 4,42 ms/image pour 130 records (**33,9 us/record**) contre 4,19 ms pour 146 (28,6 us) en gxm5 → le regroupement ne fait pas baisser le coût de décodage, il le monte un peu (~+18 % par record).
- Fil GL (cœur 2) : 460 dessins/image, occupé 15,8 ms contre 499 / 16,9 en gxm5 (~-1 ms, cœur non limitant).
- Bilan : pas de gain à l'image (attendu tant que le cœur 0 limite) ; le gain attendu sur le cœur 1 n'est pas là. Rendu des voitures à confirmer par le joueur.

## Nuit du 2026-11-25 au 26 (autonome, Vita disponible) — gxm7 en courses automatiques
Courses sans joueur : `hold_cross.txt` (✕ tenu), menus par vitacompanion. Script de test réparé (chemin avec espace non protégé : le lancement échouait sans message).
- **Aéroport, poursuite (B2/C1_V1), mode 60** : 22 fenêtres de course à **16,5-16,9 ms/image** (60 i/s), `user_main` ~12,5 ms, cœur 0 84-90 %, fil GL ~11,4 ms, ~33 records de voitures/image. Avec `single_step.txt` : identique (une seule étape par image de toute façon).
- **Silver Lake, Éliminateur (US/C3_V2), mode 60** : la voiture tenue en accélération finit immobile ; 21 fenêtres à **21,2-21,7 ms/image**, `user_main` ~12 ms, cœur 0 ~66 % (attend ~14,5 ms/flip le décodage), fil GL 21,3 ms dont **présentation 11,1 ms = attente du GPU**. Cette scène est limitée par le GPU (découpes, déjà vu le 2026-11-17 sous vitaGL : 24 ms d'attente). `single_step.txt` : identique.
- Ce que le joueur voit à Silver Lake en roulant (log gxm7 du 2026-11-25 au soir) est autre chose : cœur 0 limitant (`user_main` 18-20 ms, ~140 records de voitures), présentation < 1 ms. Deux limites distinctes à Silver Lake : le GPU dans les vues de feuillage, le cœur 0 quand beaucoup de voitures sont proches.
- Rappel `[fps] the game's steps 2, run 1` : en mode 60, le jeu fait 1 à 4 pas de 1/60 s par image selon les vblanks écoulés ; une image en retard en coûte donc une suivante plus lourde.

### gxm8 : découpes (« discard ») envoyées après les opaques, moteur GXM maison (2026-11-26 nuit)
Le GPU PowerVR de la Vita retire les surfaces cachées avant d'ombrer, sauf autour d'un dessin qui peut faire `discard` (test alpha) : il doit alors ombrer ce qui précède dans la tuile. Dans `gxm_gl.cpp`, un dessin dont le programme fragment fait `discard` (`sceGxmProgramIsDiscardUsed`), opaque, testé et écrivant la profondeur (LESS/LEQUAL/GREATER/GEQUAL), stencil coupé ou en ALWAYS avec la même écriture que sa série, est retenu ; les dessins opaques écrivant la profondeur passent devant ; tout le reste (blend, sans écriture de profondeur, autre stencil, changement de masque/scène, effacement) envoie d'abord les retenus, dans leur ordre. Seul le gagnant d'une profondeur exactement égale peut changer. Interrupteur de test `reorder_gxm.txt` (1 normal, 2 retenus en ordre inverse, 3 mesure : retenus non dessinés).
- Silver Lake (scène automatique limitée par le GPU, ~390 dessins/image dont **~206 avec discard**, presque tous avec stencil car le PSP écrit l'alpha du tampon) : 1er essai 0 retenu (la profondeur du PSP est en GREATER/GEQUAL), 2e essai 0 retenu (stencil) ; version finale : ~192 retenus en ~10 séries, ~63 opaques passés devant.
- Image (moyenne/médiane des fenêtres de course) : sans 21,2 / 21,5 ms (deux courses : 21,95/21,5 et 21,23/21,5) ; avec 21,06 / 21,0 ; ordre inverse 20,98 / 20,9. **Gain ~0,5 ms**, inverse = normal.
- Capture Vita avec / sans : décor identique au pixel (seules les voitures au loin et quelques pixels de la voiture du joueur diffèrent, scène vivante).
- **Mesure (mode 3, découpes non dessinées)** : image 16,75 ms médiane (60 i/s, limitée par la synchro), fil GL 10,8 ms, présentation 0,5 ms → les découpes coûtent **~10 ms de GPU** dans cette vue. C'est la limite GPU de Silver Lake.
- Aéroport (poursuite, auto) avec / sans réordonnancement : 16,8 / 16,65 ms médianes, 60 i/s dans les deux cas : pas de régression. Commit c8ffdd0, **actif par défaut** (`no_reorder_gxm.txt` coupe).

### FXAA léger : coordonnées des 4 prélèvements diagonaux dans le shader de sommet (2026-11-26 nuit)
- Mesure : Silver Lake (même scène, réordonnancement actif) **sans FXAA (`no_fxaa.txt`) : 16,7 ms médiane (60 i/s), fil GL 12,4 ms** contre 21,0 avec : le FXAA léger coûtait ~4 ms de GPU.
- Cause : sur le PowerVR, une lecture de texture dont la coordonnée est calculée dans le shader de pixel (`v_texcoord + décalage`) est « dépendante » (pas de préchargement). Les 4 coordonnées diagonales deviennent des varyings (`kPresentLiteVertexShader`), les 5 lectures sont préchargées.
- Silver Lake : **21,0 → 19,7 ms** médiane (fil GL 19,6). Capture Vita comparée à l'ancien FXAA : 95,5 % des pixels égaux, 2,6 % à ±1 (interpolation), décor identique à l'œil ; les plus gros écarts sont des voitures en mouvement. Commit ffbcb31. Le FXAA coûte encore ~3 ms ici (5 lectures bilinéaires d'une cible linéaire) : piste suivante possible, cible en mémoire « tiled » (attention aux relectures CPU : captures, photo Signature).
- Nouveau couple de shaders : compilé une fois au premier lancement par libshacccg ; à ajouter au dossier `shd` livré avant une version publique.

## Étape 2 (objets posés) : découpage confié au GPU (2026-11-26 nuit, commit 6839b4d)
Le test de visibilité d'une instance (0x08A40238 : 0 dehors, 1 en partie dans la vue, 2 dedans) envoyait les instances « en partie » dans 0x08859B08 : code de découpe sur chaque sommet, triangles traversant les plans de garde du GE du PSP découpés sur le CPU (0x0885A4EC) et dessinés en plus de la bande entière (le GE du PSP jette ces triangles ; notre GPU, lui, découpe tout seul et les dessinait déjà). Désormais « en partie » est traité comme « dedans » : la liste du modèle est appelée telle quelle, le GPU découpe.
- PC (courses Compact et Silver Lake, 9 captures) : écarts seulement aux bords des objets qui traversent le bord de la vue (colline au ras de la caméra, glissière, chevrons en bord d'écran), image identique à l'œil ; la référence PC est stable d'une course à l'autre (5/5 identiques). passe_piste PC 0,36-0,41 → 0,07-0,12 ms par appel.
- **Vita (courses auto, `track_time.txt`)** :

| course | passe_piste (ms/appel) sans → avec | `user_main` médiane sans → avec | image médiane |
|---|---|---|---|
| Aéroport poursuite | 3,47-3,52 → 0,85-0,87 | 12,8 → 10,15 | 16,7 → 16,7 (60 i/s, plafonné) |
| Silver Lake Éliminateur | 2,41 → 0,58 | 11,9 → 10,1 | 19,4 → 19,2 (scène limitée GPU) |

- Fil GL inchangé (bandes entières dessinées, aucun coût GPU visible). Captures Vita : rien ne manque.
- **−1,8 à −2,6 ms de cœur 0**, la limite en vraie course (log du joueur gxm7 : cœur 0 ~22 ms). Actif par défaut ; `no_gpu_clip.txt` coupe.

### gxm9 = gxm7 + les trois changements (2026-11-26 nuit)
- `pass_time.txt` (ms par image sur le cœur 0) : Aéroport passe piste 0,87, effets 0,82, voitures 0,38, 0x08A3717C 0,37, 0x08A3721C 0,27, reste < 0,1 : ~2,9 ms de passes de rendu sur `user_main` ~9,7 ; Silver Lake ~2,6 sur ~9,9. Le reste est la simulation.
- Masques de ciseaux (scissor) dessinés : 3-5 par image (compteur dans la ligne « own GXM reorder ») : négligeable.
- **Endurance** : Silver Lake 5 min et Aéroport 5 min, aucun plantage, aucun à-coup en course (seul à-coup : la capture d'écran du script à la fin).
- PC Lakeside : découpage GPU des objets posés, 4 captures, quelques pixels d'écart.
- Diagnostic PC des variantes : ~12 dessins/image avec texture projetée (lecture dépendante sur la Vita) sur ~460 : pas rentable, non changé.
- PGO (bibliothèque `out/vita-pgo-gen` du 24/11, toujours valable : code généré inchangé) reliée à gxm9, A/B Aéroport auto en alternance (2 courses chacun) : `user_main` médiane 9,85 / 9,70 (PGO) contre 10,0 / 9,6 (normal) : **aucun gain mesurable**, non gardé.

## gxm10 / gxm11 : calculs de couleur en demi-précision dans les shaders de pixel (2026-11-26 nuit)
Les découpes font ombrer toutes les couches de feuillage : le coût par pixel du shader compte. Le shader de dessin (variantes) calcule ses couleurs en `hvec4/hvec3/hfloat` : `half` sur la Vita (la traduction Cg définit `GXM_CG`), `vec4/float` ailleurs (PC inchangé). Coordonnées de texture, positions et seuils des tests alpha/couleur gardent leur précision (demi-précision : `alpha×255` à moins de 0,2 de la valeur exacte, marge des tests 0,5 ; couleurs à ±1 niveau).
- gxm10 (shader de dessin) : Silver Lake, même phase de course, 2 courses : **19,1 → 17,1 ms** (fil GL 19,1 → 17,0). Les 65 variantes se recompilent au premier lancement (~2,5 s chacune, ~2,7 min), ensuite depuis le cache.
- gxm11 (+ FXAA léger en demi-précision) : **Silver Lake 16,5-16,8 ms par fenêtre = 60 i/s** (plafonné par la synchro), fil GL 16,5.
- Image : capture gxm11 au même cadrage que gxm8 (pleine précision, ancien FXAA) : 86,9 % des pixels égaux, 96,6 % à ±1, 98,9 % à ±4 ; les écarts plus grands sont les lignes d'interpolation du FXAA, les voitures au loin et le reflet animé de la voiture.
- À faire avant une version publique : régénérer le dossier `shd` livré (toutes les paires ont changé).
- gxm11, confirmations : Silver Lake 3 min médiane 16,70 ms, Aéroport 3 min 16,75 ms ; mode 30 (`fps60.txt` retiré le temps d'une course puis remis) : Silver Lake 33,2-33,5 ms stables ; menus : zones fixes de l'interface identiques à 95-97 % au pixel avec gxm9 (le reste : vidéo de fond sous les panneaux translucides).

### Bilan de la nuit (gxm7 → gxm11, installé sur la Vita)
| changement | effet mesuré (Vita) | image |
|---|---|---|
| découpes retenues après les opaques (c8ffdd0) | GPU −0,5 ms (Silver Lake) | identique (décor au pixel) |
| FXAA léger : coordonnées en varyings (ffbcb31) | GPU −1,3 ms | ±1-2 sur 4 % des pixels |
| objets posés découpés par le GPU (6839b4d) | cœur 0 −1,8 à −2,6 ms (passe_piste 3,5 → 0,86 ms) | bords d'objets au ras de la vue |
| couleurs en demi-précision, shader de dessin (fcb907c) | GPU −2 ms | ±1 niveau |
| FXAA en demi-précision (8df92f4) | GPU ~−0,4 ms | ±1 niveau |
Courses automatiques : Aéroport 60 i/s (déjà le cas, cœur 0 12,8 → ~10 ms de `user_main`), **Silver Lake 21,5 → 16,7 ms (60 i/s)**. Non vérifié : une vraie course avec beaucoup de voitures proches (log du joueur gxm7 : cœur 0 ~22 ms, attendu ~19-20 ms avec gxm11).

### 2026-11-26 matin — vraie course du joueur, gxm11 (Silver Lake C3_V1, mode 60)
| | gxm7 (même circuit) | gxm11 |
|---|---|---|
| image (médiane) | 22,55 ms | 21,0 ms (~48 i/s) |
| user_main (cœur 0) | 19,0 ms | 17,4 ms |
| fil GL | 15,9 ms | 14,0 ms |
Cœur 0 à 96 % : c'est lui qui limite en vraie course (user_main seul > 16,7 ms). Prochaine piste : décharger le cœur 0 (enqueue GE, son natif).

### gxm12 mesuré sur la Vita puis annulé (2026-11-26)
Silver Lake Eliminator auto, 2 courses par côté (out/remote/g12_sl_on1/2, off1/2) :
| | partagée | seule (cœur 0) |
|---|---|---|
| copie ms/image | 0,30-0,44 | 0,39-0,42 |
| EnQueue ms/image | 0,83-0,87 | 0,81 |
| image moyenne (médiane) | 18,7 (16,65) | 17,1 (16,75) |
La copie est limitée par la mémoire, pas par le cœur : à deux cœurs elle ne va pas plus vite, et l'attente du cœur 3 crée des pics (« waited 3.0 for the GE front end »). Régression de la moyenne → commit annulé.
Coût restant de l'envoi des listes en course auto : prépasse 0,33 + copie 0,40 ms ; en vraie course (joueur) 0,75 + 0,5.

### Contention du cœur 0 aujourd'hui (gxm11, courses auto, 2026-11-26)
Fenêtres alternées (même course), `user_main` :
| Silver Lake auto | normal | sans enregistrement ni dessin (`decode_skip_ab`) | sans dessin GL (`draw_skip_ab`) |
|---|---|---|---|
| user_main | ~10,0-10,2 ms | ~8,4-8,6 | ~9,3-9,5 |
Aéroport auto : ~9,6-10,2 contre ~7,9-8,3 sans enregistrement.
Lecture : le travail des autres cœurs coûte ~1,7 ms (17 %) au code du jeu en course auto ; dessin GL + GPU ~0,5 ms, enregistrement des dessins sur le cœur 1 ~1,2 ms. En vraie course (user_main 17,4, voitures 4 ms de décodage) la part est sans doute plus forte (~2-3 ms), non mesurable sans joueur.
Bilan du cœur 0 en vraie course (gxm11, joueur) : user_main 17,4 + interruptions 1,5 (EnQueue 1,35 : prépasse 0,75 + copie 0,5, toutes deux limitées par la mémoire) + SND 1,0 + ATRAC 0,1-0,7 + hors fils 0,5 ≈ 21 ms. Il manque ~4,3 ms pour 60.

## gxm13 : indices de retour dans le code du jeu (2026-11-26)
Code du jeu (cœur 0, ~17,4 ms en vraie course, profil plat) : on agit sur tout
le code produit d'un coup. Un `jr $ra` d'une fonction appelée depuis la même
unité passait par la table d'entrées + le grand `switch` (saut indirect, mal
prédit sur le Cortex-A9). Les indices de retour (déjà dans `codegen_main.cpp`,
coupés à la génération par `PSPRECOMP_NO_RETURN_HINTS=1`) comparent d'abord
l'adresse de retour à celles des `jal` de la même unité, avec un saut direct
chacun. Mesurés le 30/10 seulement sur PC (x86, prédiction indirecte bien
meilleure) et en lecture statique : neutres, jamais mesurés sur la Vita.
- `profiles/burnout/tools/add_return_hints.py` les ajoute au corpus déjà
  patché (même règle que le générateur : 8 au plus, fonction = cible de `jal`
  la plus proche en dessous). Un indice n'est qu'un `goto` vers l'étiquette de
  cette même adresse : il ne change que la vitesse. 6 636 retours sur la Vita
  (corpus `PSPRecomp/out/gen_rh16`), 392 dans les unités remplacées
  (`out/overrides/vita_rh`, `pc_rh`) ; hors indices, unités identiques.
- Bibliothèque Vita : `out/vita-rh-gen` (mêmes options que `PSPRecomp/out/vita`),
  unités 0045/0051 reprises de l'ancienne bibliothèque comme pour la PGO
  (`libburnout_generated_spliced.a`) ; 18 min de compilation.
- **PC** (bibliothèque précompilée + unités remplacées avec indices,
  `out/pc-rh`) : empreinte RAM `8ab7f406df980b4c` identique, 5 captures
  identiques à l'octet.
- **Vita** (Silver Lake, course auto 100 s, fps60, alterné 13/11/13/11) :

  | | image moy. | `user_main` moy. (méd.) | irq |
  |---|---|---|---|
  | gxm13 n°1 | 16,67 | 10,83 (10,75) | 1,00 |
  | gxm11 n°1 | 18,64 | 10,28 (10,35) | 1,15 |
  | gxm13 n°2 | 16,76 | 10,74 (10,50) | 1,05 |
  | gxm11 n°2 | 16,55 | 10,72 (10,55) | 1,05 |

  **Aucun gain** (code du jeu 10,8 contre 10,5 ms, dans le bruit) : les
  retours par la table ne pèsent pas sur le Cortex-A9 non plus. Annulé :
  retour à la bibliothèque d'origine (gxm11) ; le script reste comme outil.
  Conclusion pour la piste « code du jeu » : après -O3, table de pages,
  préfixes VFPU connus, divisions natives, registres locaux (rejetés),
  PGO (rien) et indices de retour (rien), le coût restant est surtout
  la mémoire (banc sans affichage 9,2 ms contre ~17 ms en course réelle).

## gxm14 : gêne mémoire dans la vraie course du joueur (2026-11-26 soir)
`half_skip_ab.txt` : une fenêtre de 600 flips sur deux, une image sur deux
n'est ni enregistrée ni dessinée (affichage 30 i/s, jeu à sa vitesse). Joueur :
Road Rage, Silver Lake (US/C3_V1), voiture Super, mode 60, log
`out/remote/user_gxm14/race.log`. Le compteur « frames skipped » ne compte pas
ces images ; les fenêtres sont reconnues au fil GL (occupé ~7 ms contre ~14-19).
Fenêtres de course (~110-210 records de voitures/image) :
- moitié enregistrée (12 fenêtres) : fil GL 6,3-9,6 ms, `user_main` moyenne **18,3** ms ;
- normales (10 fenêtres) : fil GL 13,9-18,8 ms, `user_main` moyenne **18,1** ms.
**Diviser par deux le travail des cœurs 1 et 2 ne change pas le code du jeu.**
Dans la vraie course, la gêne mémoire venue de l'enregistrement et du dessin
est < ~1 ms : les ~7 ms d'écart avec les courses auto (10,5 ms) sont du travail
du jeu en plus (voitures proches, trafic, Road Rage). Réduire le trafic des
cœurs 1/2 ne peut plus aider ; la cible est le calcul du jeu lui-même dans ce
type de course (profil Vita à faire en vraie course).
Vita remise en gxm11, interrupteur retiré.

## gxm15prof : profil du code du jeu dans la vraie course du joueur (2026-11-26 soir)
Étiquettes de blocs ajoutées après coup (`add_profile_labels.py`, 97 176 blocs,
bibliothèque `out/vita-prof-gen`), échantillonneur sur le cœur 2, une section
par 5 s marquée du numéro de flip (`ux0:data/burnout-gl-profile.txt`). Joueur :
Road Rage, Silver Lake C3_V1, voiture Super. Course = flips 5400-11400 (27
sections, 98 601 échantillons ; `user_main` 18,8 ms, image 21,9 ms : la version
étiquetée est à peine plus lente). Rapport : `profile_report.py`,
`out/remote/user_gxm15prof/race_profile.txt`.
- Code du jeu 63,8 % des échantillons, imports et hôte 36,2 %.
- Imports : sceGeListEnQueue 16,7 % (le journal ne compte que ~1,5 ms
  d'interruptions : l'étiquette reste sur l'import pendant le travail hôte
  qui suit, ~2 ms mal attribués), sortie audio bloquante 3,8 %, SAS (volume,
  fin de voix, état) ~7,8 % au total, sceKernelDelayThread 2,6 %, ATRAC 1,5 %.
- Fonctions du jeu (part de tous les échantillons) : `dessin_sous_objet`
  0x08842A84 7,4 % (crochet natif des voitures), particules 0x088486D8 4,1 %,
  `dessin_objet` 0x088439BC 4,0 %, matrice 0x088586C4 3,0 %, vue monde
  0x08855C58 2,1 %, mélangeur 0x08A75D98/0x08A76B1C/0x08A76EF8 ~4,4 %,
  marques de pneus 0x0884AB9C 1,6 %, __umoddi3/__udivdi3 2,5 %, collision
  sphère/décor 0x08A3C868 1,1 %, puis une longue traîne (les 45 premières
  font 73 % du code du jeu).
- Lecture : la **production des dessins sur le cœur 0** (voitures, objets,
  particules, matrices, vue, marques de pneus) pèse ~22 % des échantillons,
  ~4,5-5 ms par image dans cette course (auto : ~3 ms) ; le son (SAS, sortie,
  mélangeur) ~3 ms ; la simulation, le reste.
- Rappel (autre portage) : un crochet natif compte son temps sur l'étiquette
  du bloc d'entrée ; ce qu'il fait après un import retombe sur l'import.

## gxm16 (mesure) : temps du cœur 0 dans les producteurs natifs des voitures (2026-11-26 soir)
Chronos par étape dans `subobj_impl` / `objet_record` (car_native.cpp), ligne
« [carnative] core 0 ms/frame ». PC : ~0,8 µs par sous-objet, captures
identiques. **Vita, course du joueur** (Road Rage Silver Lake, voiture Super,
`out/remote/user_gxm16/race.log`, fenêtres de course) : sous-objets
**~1,5-2,1 ms/image** (~60-95 appels, ~130-195 lots) dont **os 0,65-1,0**,
vérifications 0,2-0,3, texture 0,15-0,2, records + reflet + état 0,45-0,65 ;
objets entiers 0,35-0,75 ms (sous-objets compris). Le calcul des os (~5 µs par
lot de 6 os) refait chaque os de table pour chaque lot qui l'utilise.

## gxm17 : os des voitures calculés une fois par appel (2026-11-26 soir)
`batch_bones_memo` : chaque entrée de la table d'os est composée avec S une
seule fois par appel de sous-objet (mêmes entrées, même calcul : mêmes
valeurs). Coupe : `no_bone_memo.txt` / `PSPRECOMP_BURNOUT_BONE_MEMO=0`.
PC : empreinte `8ab7f406df980b4c`, 5 captures identiques ; contrôle des os
contre le code du jeu (`PSPRECOMP_BURNOUT_CAR_BONES_CHECK`) : 2 492 424
valeurs, 0 différente.
- **Vita gxm17, course du joueur** (même circuit, `out/remote/user_gxm17/race.log`,
  fenêtres de course) : os **0,30-0,49 ms/image** pour ~130-210 lots
  (~2,4 µs le lot) contre 0,65-1,0 (~5,2 µs) en gxm16 : **~-0,4 ms** ; sous-objets
  ~1,1-1,7 ms. `user_main` moyenne 17,95 (médiane 17,7) contre 18,85 (18,65),
  image 21,8 contre 22,0 (courses différentes : bruit ~0,5 ms). Gardé.

## Choix de la voiture : à-coups de ~200 ms (recherche, 2026-11-26 soir)
Log du joueur (gxm16/gxm15prof) : à chaque changement de voiture, une image de
160-240 ms, « game code » (aucune lecture de fichier, pas le rendu). Profil
gxm15prof des sections du choix de voiture : `__umoddi3` 7,6 % + `__udivdi3`
6,5 % des échantillons (28 % du code du jeu, natives), 0x08851C70 (liste de
sprites 2D) 8,6 %, conversion nombre → chiffres 0x08A39C48 3,5 %.
Compteur des appelants (mesure PC seulement, retiré : la recherche linéaire
par appel coûte) : toutes les divisions viennent de 0x08A39C48 (deux par
chiffre), elle-même appelée surtout depuis **0x08A68C40** (fonction de mise en
forme du texte, type sprintf ; aussi 0x08A68BD4) et, au chargement des menus,
0x089B4D30. Au choix de voiture : ~13 000 divisions par image (65 536 en 5
images). En course : ~60 par image. Prochain pas : l'appelant de la mise en
forme (un niveau de pile plus haut) pour savoir quel texte est refait.

## gxm18 : natives du jeu par groupe, course du joueur (2026-11-26 soir)
`native_ab.txt` en rotation de 4 fenêtres de 300 images (tout coupé, vue/matrices,
particules, autres : marques de pneus, effets, arbres, passe 0x08A3717C), PC
identique. Joueur, Road Rage Silver Lake, `out/remote/user_gxm18/race.log`,
fenêtres de course (records ≥ 80), 5-6 fenêtres par groupe :

| fenêtre | `user_main` moy. (méd.) | image moy. |
|---|---|---|
| tout en code traduit | 18,10 (17,50) | 23,2 |
| vue/matrices natives | 17,70 (18,35) | 20,8 |
| particules natives | **21,53 (21,95)** | 20,8 |
| autres natives | 19,53 (19,70) | 25,2 |

Particules natives nettement plus lentes (+3 ms), autres plus lentes (+1,4),
vue/matrices dans le bruit (moyenne −0,4, médiane +0,9). Comme sous vitaGL
(tex133) : les conversions mécaniques (`to_native.py`) restent plus lentes que
le code traduit sur la Vita, même sous GXM. **Réglages inchangés (toutes
coupées).** Vita remise en gxm17, interrupteur retiré.

## gxm19 : son verrouillé voix par voix, listes gardées, os copiés une fois (2026-11-26 nuit)
- SAS natif (cœur 3) : le mixage prenait `snd_native::g_mutex` pour tout un
  grain ; chaque appel SAS du jeu (SetVolume, GetEndFlag…, ~7,8 % des
  échantillons du profil) attendait. Désormais un verrou par voix
  (`sas::mix_begin/mix_one/mix_end`, tampon propre ; `no_sas_steps.txt` :
  comme avant). Vérifié par un vidage du son (`sas_dump.txt` →
  `sas_dump.raw`, 240 s) et à l'oreille par le joueur : son normal (la
  saturation des moments chargés est celle du mélange du jeu, code inchangé).
- Listes de modèles des voitures gardées 32 images, os des records poussés
  sans seconde copie. PC : empreinte et 5 captures identiques.
- Vita, course du joueur (`out/remote/user_gxm19`) : fil SND ~0,8 ms contre
  ~1,0-1,1 ; vérifications des voitures inchangées (~0,2 ms : ce n'était pas
  la relecture des listes) ; `user_main` 18,5 (bruit d'une course à l'autre).

## gxm20 : log écrit par blocs (2026-11-26 nuit)
Les « pires images » de ~100-165 ms tombaient pile aux rapports de 300 flips
(1800, 3001, 5101, 6000…) : stderr sans tampon, chaque fprintf du rapport
était une écriture sur la carte (~0,5 ms par image en moyenne, à-coup toutes
les 5 s, dans toutes les mesures précédentes). Tampon de 64 Kio vidé une fois
par rapport (`log_unbuffered.txt` : comme avant, aucune ligne perdue en cas de
plantage). PC : empreinte et 5 captures identiques.

## gxm21 : voitures déformées en natif, course du joueur (2026-11-27 matin)
Sous-objets dont les sommets ne sont pas dans les modèles fixes (voitures
froissées : sommets en 0x09C5xxxx-0x09CBxxxx) dessinés en enregistrements
natifs marqués `dynamic` (le décodage hache leurs sommets en entier à chaque
dessin et refait le maillage s'ils ont changé), au lieu du code du jeu. Joueur
(Road Rage Silver Lake, crashs exprès, `out/remote/user_gxm21/race.log`) :
**rendu des voitures abîmées correct** ; plus de repli « vertices » (sauf deux
fenêtres 2,6 / 0,5). Image moy. 21,2 ms, `user_main` 18,05 (bruit). Log par
blocs (gxm20) confirmé : plus aucun à-coup « hitch » en course, pires images
25-64 ms contre 100-165 ms avant. Actif par défaut à partir de gxm22.

## gxm22 : particules écrites à la main (PLAN_NATIF étape 1, 2026-11-27)
`particles_native.cpp` : 0x088486D8 réécrite à la main (même arithmétique,
même ordre ; le genre « sprites qui tournent », réglage +0xB0 == 5, reste au
code du jeu). PC : course Compact avec la version à la main, empreinte
`8ab7f406df980b4c` et 5 captures identiques ; contrôle « appel »
(`PSPRECOMP_BURNOUT_PARTICLES_CHECK=1`, mémoire hors pile morte, registres
conservés, curseur de liste) : **2 048+ appels, 0 différence**. (Le mode de
contrôle global plante tout seul vers l'image 900 dans l'unité 0140, avec ou
sans cette version : défaut ancien, d'où le contrôle des seules particules.)
Vita, course du joueur (Road Rage Silver Lake, crashs, `particles_hand_ab.txt`
fenêtres alternées, `out/remote/user_gxm22/race.log`) : aucun défaut vu ;
fenêtres avec 17,41 (méd. 17,20) contre sans 17,50 (16,45) ms de `user_main`,
image 20,36 contre 20,75 : **dans le bruit** (la conversion mécanique perdait
3,4 ms). Gardée (consigne : natif sans gain visible = étape terminée), active
par défaut à partir de gxm23 (`no_particles_hand.txt` coupe).

## gxm23 : chronos des voitures coupés (2026-11-27)
Les chronos par étape des voitures (gxm16) restaient actifs : ~5 lectures
d'horloge (appel système, ~1 µs sur la Vita) par sous-objet, ~375 par image.
Coupés par défaut (`car_timers.txt` les remet). PC identique.
Courses du joueur (Road Rage Silver Lake, fenêtres de course) :

| version | image moy. (méd.) | `user_main` moy. (méd.) |
|---|---|---|
| gxm21 | 21,22 (21,05) | 18,05 (17,70) |
| gxm22 (particules à la main en A/B) | 20,54 (20,50) | 17,45 (16,70) |
| gxm23 | 20,24 (20,10) | 17,19 (17,00) |

Tendance −1 ms d'image en trois versions (~47 → ~49,5 i/s), à prendre avec le
bruit d'une course à l'autre (~0,5 ms).

## gxm24-gxm25 : matrices à la main par défaut, os des voitures sur le cœur 1 (2026-11-27)
- gxm24 : matrices/vue écrites à la main actives par défaut (`worldview_ab.txt`
  A/B, `no_native_worldview.txt` coupe) ; os des voitures calculés par le fil
  de décodage à partir des entrées copiées par le fil du jeu (S, A, entrées
  de table utilisées ; formule partagée `car_bone_of`, mêmes bits ;
  `no_defer_bones.txt` coupe). PC : empreinte et 5 captures identiques.
- Course du joueur gxm24 (`out/remote/user_gxm24`) : `user_main` moy. 16,74
  (gxm23 : 17,19), image 20,31 (20,24). A/B matrices : avec 16,57 / sans 16,96
  (médianes 17,30 / 17,25) : dans le bruit. **Défaut** : dessins de voitures
  perdus dans 3 fenêtres (jusqu'à 5,9/image) : l'anneau de 1 024 blocs
  d'entrées était réécrit avant lecture dans les moments chargés.
- gxm25 : entrées dans un anneau de flottants de 2 Mio (en-têtes à part,
  seulement les entrées utilisées), contrôle d'écrasement avant de garder le
  résultat. PC : empreinte et 5 captures identiques, 0 perdu.
- Bug du klaxon bloqué (issue #3, jeu d'origine) revu par le joueur en
  gxm24 : la correction `patch_horn.py` n'est pas dans le corpus de cette
  branche (faite sur laps-0.0.4) : à intégrer.
- **gxm25 sur la Vita (joueur) : plantage en course** (psp2dmp : fil de
  décodage, `car_group_draw`, `records[n - 1]` lu hors du tableau : la tête du
  groupe a été réécrite par le fil du jeu entre le test du groupe et la
  lecture, n = 0) et **gels ~90-120 ms une fenêtre sur deux** (pires images
  des fenêtres : 98, 103, 110, 89, 121… contre 30-50 en gxm23/24). Mémoire
  stable (80-85 Mio en usage) : pas de saturation. Os différés mis en cause
  (seul changement par rapport à gxm24) : **coupés sur la Vita**
  (`no_defer_bones.txt`) en attendant d'en trouver la cause ; garde ajoutée
  dans `car_group_draw` (groupe < 2 ou séquence de tête différente : compté
  perdu, pas lu).
- gxm25 + `no_defer_bones.txt` (2e course du joueur, `out/remote/user_gxm25b`) :
  **45 gels > 120 ms en course** (gxm21/23/24 : 0), toujours aux flips
  multiples de 600 (1800, 2400, 3000…) : ~130-170 ms de « game code », puis
  ~120-215 ms d'attente du décodage 6 flips plus tard. Les os différés ne sont
  donc pas seuls en cause : gxm25 diffère de gxm24 par l'anneau de flottants
  (2 Mio statiques) et par les matrices à la main en permanence (gxm24 : A/B).
  Cause non trouvée. Aussi : un gel de 10,4 s avec la voiture invisible =
  **variante de shader 183AC602 compilée en pleine course** (66e, absente du
  dossier `shd` livré) : à ajouter aux variantes connues.
- **Vita remise en gxm23** (dernière version sans gel ni plantage).
- **Cause des gels réguliers trouvée (2026-11-27 après-midi) : le dossier
  `ux0:data` encombré**, pas le code. 95 vieux logs (`.log`/`.log.prev`) et
  fichiers de plantage supprimés vers 14 h ; ensuite gxm23 (course du joueur :
  0 gel) et **gxm27 (course du joueur : 0 gel, pires images 26-109 ms ; à
  midi, même version : 36 gels)**. L'écriture du log sur la carte, une fois
  par rapport, devenait lente (~130 ms tous les 600 flips, le fil de décodage
  bloqué derrière). À faire : garder `ux0:data` propre (vieux logs et
  psp2dmp) à chaque séance FTP. gxm28 (retour à gxm23) abandonnée.
- Courses automatiques Silver Lake en tenant R (sauvegarde du joueur :
  accélérer = R ; script `auto_r.sh`) : gxm24 et gxm27 à ~60 i/s
  (16,5-17,1 ms, `user_main` ~10 ms, 40-68 records/image), sans gel.

## gxm29 : os des voitures faits sur le cœur 3, matrices à la main par défaut (2026-11-27)
Le fil du front GE (cœur 3) calcule, à chaque liste, les os de tous les blocs
d'entrées publiés ; le décodage (cœur 1) les recopie (ou les calcule si le
cœur 3 est en retard). PC : empreinte et 5 captures identiques, 0 perdu.
Course du joueur (Road Rage Silver Lake, carte nettoyée, `out/remote/user_gxm29`) :
**voitures qui clignotent 2 fois** (dessins perdus : 3,6 et 8,1/image dans deux
fenêtres) ; image moy. 21,18 (méd. 20,40), `user_main` 17,91 (17,05) ; course
plus chargée (jusqu'à 250 records/image, cœur 1 jusqu'à 97 %). Les pertes ne
venaient donc pas seulement des écritures lentes du log : avec les os différés,
le décodage perd encore des dessins dans les moments les plus chargés.
**Os différés coupés sur la Vita** (`no_defer_bones.txt`) ; matrices gardées.
Essai PC « arbres façon PSP » (triangle supprimé si un sommet sort de la
profondeur 0-65535 ou w ≤ 0) : **faux**, une grande partie de la scène
disparaît (route, bâtiments, voitures) ; règle exacte de la PSP à trouver.

## gxm30 : file des voitures avec attente (règle de Doro), os sur le cœur 3 (2026-11-27)
Le fil du jeu attend (4 ms au plus, pas de nouveau tant que le décodage n'a
pas bougé) avant de réécrire un record que le décodage n'a pas lu
(`g_car_seen`). Os des voitures faits sur le cœur 3 (gxm29), matrices à la
main, particules à la main. PC : empreinte et 5 captures identiques, 0 perdu.
Course du joueur (Road Rage Silver Lake, chargée : 90-183 records/image,
`out/remote/user_gxm30`) : **0 dessin perdu, 0 « ring full », 0 gel** (pires
images 25-90 ms) ; image moy. **19,62** (méd. 19,60, ~51 i/s), `user_main`
**16,65** (16,40) contre gxm27 20,17 / 17,37 et gxm29 21,18 / 17,91.

## Profil gxm30 dans la course du joueur (2026-11-27 soir)
Version de mesure gxm30prof (bibliothèque étiquetée `out/vita-prof-gen`),
Road Rage Silver Lake, flips 2400-8100, 78 168 échantillons (~19,6 ms/image) :
rendu voitures/objets/particules/matrices 37 % (~7,3 ms), passes et effets
11 % (~2,2), son 8 % (~1,5), textures 3 % (~0,6), collisions 3 % (~0,6),
imports/hôte 30 %. Fonctions : **marques de pneus 0x0884AB9C 7,9 % (~1,5 ms,
code traduit)**, 0x08A352E8 5,4 % (crochet natif de passe_piste), 0x08847E88
4,9 % (en fait les particules écrites à la main : l'étiquette reste sur le
dernier bloc du jeu appelé avant la boucle native ; avec 0x088486D8 2,4 %,
~1,4 ms de particules), objets 0x088439BC 4,5 % et sous-objets 0x08842A84
4,5 % (natifs, ~1,8 ms), 0x0884FEE0 2,4 %, vue 0x08855C58 1,7 %, 0x0884DFFC
1,6 %. Prochaine cible : les marques de pneus écrites à la main.

## gxm31-37 : effets des roues à la main, gels périodiques trouvés (2026-11-27 nuit)

- `0x0884AB9C` écrit à la main (`skid_native.cpp`). Ce n'est pas une trace au sol : c'est un effet par roue (4 groupes, une couleur chacun), des points avec vitesse et gravité, étirés en traînées. PC : 8192/8192 appels identiques (RAM entière hors pile morte), 5/5 captures identiques. Seul écart en fin de course : 3 mots de remplissage (4e case de matrices) que le jeu remplit avec des registres VFPU laissés par la fonction ; état de jeu identique.
- Gels toutes les 600 images (0,2 s à 3,6 s, de plus en plus longs) dans les courses du joueur gxm31-36, avec ou sans la version à la main. Cause : `perf_counters.cpp` ouvrait, écrivait et vidait `burnout-perf.log` sur la carte depuis le fil du jeu et le fil graphique (verrou commun) à chaque fenêtre de 600 images. Fausses pistes écartées par mesure : la version à la main (A/B joueur), le ménage des caches (5 s : pire, annulé), les attentes GXM, les opérations GL, les phases de replay (gxm33-36).
- gxm34 : log asynchrone (anneau 1 Mio + fil d'écriture). gxm37 : les lignes des compteurs passent par lui.
- Courses automatiques Silver Lake (R tenu, 12 000 images, même trajet), gxm37 :
  - sans la version à la main : 19,12 ms/image, user_main 11,27 ms ;
  - avec : 18,95 ms/image, user_main 11,09 ms (−0,18 ms ; peu d'effets de roues dans une course automatique) ;
  - plus aucun gel périodique ; seul gel = la capture d'écran de fin du script.
- Course du joueur gxm35 (18 000 images, avant le correctif) : 21,0 ms/image en moyenne.

## gxm38-40 (nuit du 27 au 28)

- gxm38 : sommets de l'effet des roues calculés sur un fil à part (cœur 3) ; le cœur 0 garde les tests d'âge, les mots de liste et le pointeur ; rendez-vous avant sceGeListEnQueue et les mises à jour de stall. PC : empreinte RAM et 5/5 captures identiques. Vita, course automatique : 514 lots, 1 rendez-vous sur 2400 a attendu (0,03 ms). Gain non mesurable en course automatique (presque pas d'effet de roues) : à mesurer dans la course du joueur.
- gxm39 : le parcours préalable de la liste saute d'un coup les séries de mots qu'il ignore. PC : 2048 listes parcourues des deux façons, 0 différence ; captures identiques. Vita, course automatique : parcours 0,45 -> 0,34 ms/image.
- gxm40 (annulé) : copie de la liste faite par le front end (cœur 3) au lieu du cœur 0. PC : une capture fausse à 54 % au 2e essai (le jeu réécrit une partie du tampon juste après l'envoi). Retour au code de gxm39.
- gxm41 : verrou du son (appels SAS du cœur 0 contre le fil SND_SAS natif) en verrou à attente active. Vita, course automatique : fil SND_SAS 2,2 -> 1,1 ms/image, user_main -0,12 ms. no_sas_spin.txt : l'ancien verrou du système.
- gxm42 : particules à la main avec préchargement 6 particules en avance : 138 -> 77 µs par appel (une seule mesure de 4096 appels), user_main -0,12 ms. Chronomètres [hand] par appel.
- gxm43 : effet des roues avec préchargement des groupes de points : 64,5 -> 62,9 µs par appel. Course automatique : user_main 10,83 ms (11,27 en gxm37).
- gxm44 (annulé) : comparaisons de flottants sur les bits entiers (pour éviter vcmpe+vmrs) : plus lent (62,9 -> 70,5 µs par appel ; le passage d'un registre flottant à un registre entier coûte aussi). Retour à gxm43.
- Profil de la course automatique gxm43prof (flips 2400-11500, 157 845 échantillons) : 32 % du cœur 0 en attente (sortie audio bloquante 16,9 %, sceKernelDelayThread 15,4 %) : la course automatique n'est pas limitée par le cœur 0 (Silver Lake : processeur graphique, feuillage découpé). Envoi de liste 7,4 %, passe_piste native 2,1 %, son 08A66-08A7F 5,0 %, voitures/objets 1,6 %, particules 0,38 %, effet des roues 0,07 %. Les gains de la nuit sur le cœur 0 se mesurent dans la course du joueur.
- Particules sur un autre cœur : réserve fixe de 143 208 octets (sommets de 10 octets) sans contrôle de débordement par le jeu ; possible avec réservation au pire cas et garde-fou, à décider après le profil de la course du joueur.
- gxm45 : particules après leur test d'âge calculables sur un fil à part (réservation au pire cas dans le bloc de 143 Ko, remplissage par des NOP, garde-fou de débordement). Désactivé par défaut (particles_async.txt). PC : chemin normal exact sur 4096 appels, chemin à part 5/5 captures identiques. Vita, course automatique : 4835 lots, 146 laissés au cœur 0, 0 attente ; cœur 0 96 -> 82 µs par appel seulement (le coût est la lecture des particules pour le test d'âge).
- Recherche (PC, PSPRECOMP_BURNOUT_COPY_DIFF) : entre l'envoi d'une liste et son parcours 6 ms plus tard, le jeu modifie des mots de cette liste à des endroits variables (6 à 650 mots). La copie de la liste doit rester faite à l'envoi, sur le cœur 0 (explique l'échec de gxm40).

## Course du joueur gxm43prof (2026-11-28 matin)

- Road Rage Silver Lake (C3_V1), 8 400 flips, profil fenêtres 11-38 (72 391 échantillons). Image 20,6 ms en moyenne (gxm30 19,7 ; gxm34 20,6 ; gxm35 21,1 ; gxm36 20,4 : trajets différents, pas de régression visible). user_main 17,6-21,7 ms/flip : le cœur 0 limite la course (sortie audio bloquante 3 % seulement).
- Cœur 0 (ms/image ~20) : envoi de liste 2,67 (parcours préalable ~0,7 + copie ~0,6 de 125-185 Kio, en interruption 1,2-1,8), sous-objets natifs 1,26, passe_piste native 1,03, 0x08A63180 0,74 (étiquette du code natif de l'effet des roues), objets 0,68, attente vblank 0,68, sortie audio 0,65, particules 1,05 (0,56 + 0,49 ; 1,45 en gxm30), 0x08A98B38 0,50, collisions 0x08A3C868 0,28.
- Effet des roues : 1,56 ms (gxm30, code traduit) -> ~0,7 ms restés au cœur 0 (tests et mots de liste ; 87-140 µs par appel dans la course du joueur). Aucun rendez-vous n'a attendu (0 sur 6000).
- Son : aucun craquement avec le verrou à attente active (gxm41), confirmé par le joueur.
- Fichiers : out/remote/user_gxm43prof (log, profil, race_profile.txt).

## gxm46 : copie à l'envoi au plus juste (2026-11-28 matin)

- Recherche (PC, sonde retirée) : `passe_piste` n'écrit pas dans la liste principale copiée à l'envoi (08400000-0845xxxx) mais dans sa propre liste (vers 08500000), appelée et non copiée : la rendre « directe » ne réduirait pas la copie. Ce qui la remplit (Silver Lake) : ~3 000 mots de commandes, le bloc des particules (143 200 octets), un bloc de 158 992 octets, le bloc de l'effet des roues (12 096) et de petits blocs. La copie gardait de chaque bloc la partie jusqu'au dernier pointeur **plus 32 Kio de marge** : ~64 Kio de trop par liste.
- gxm46 : le parcours à l'envoi calcule la fin exacte de chaque dessin (VTYPE, PRIM : nombre de sommets × taille du sommet) et suit les sous-listes rangées dans la liste ; la marge ne reste qu'après les pointeurs sans étendue connue (sommets indexés, patchs, état laissé par une sous-liste d'ailleurs). Trous de 4 Kio au moins. Le décodeur arrête sa fenêtre de lecture au début du trou suivant (il lisait 16 Kio après le JUMP qui saute un bloc). Coupe : Vita `no_exact_holes.txt`, PC `PSPRECOMP_BURNOUT_EXACT_HOLES=0`.
- PC : Compact 119-136 -> 55-64 Kio copiés par liste, Silver Lake 121 -> 77 ; empreinte RAM, totaux de rendu et captures (5 + 4) identiques à la marge ; 0 lecture dans les trous ; parcours lent et rapide : 1024 listes, 0 écart.
- Vita, course du joueur gxm46 (Silver Lake) : copie 0,55-0,6 -> 0,23-0,35 ms/image (140 -> ~70 Kio par liste), mais parcours préalable 0,3-0,9 -> 0,9-2,6 ms : bilan négatif (image 22,5 ms en moyenne, trajet différent). Sur PC, suivre les sous-listes rangées dans la liste ne change pas les tailles copiées (les lectures dans les trous venaient de la fenêtre du décodeur).
- gxm47 : le parcours ne suit plus ces sous-listes (leur début garde la marge, comme avant). PC : Compact 55-64 Kio, Silver Lake 77-98 Kio par liste (comme gxm46) ; empreinte RAM, totaux de rendu et 5 + 4 captures identiques à la marge ; 0 lecture dans les trous ; parcours lent et rapide 1024 listes, 0 écart. Reste à voir sur la Vita si l'arrêt sur PRIM/VTYPE coûte aussi.
- Vita gxm47 : copie 0,25-0,35 ms (60-85 Kio), parcours ~1,3 ms. gxm48 (dessins de chaque bloc trouvés par recherche dans une liste triée, au lieu de tous les dessins pour chaque bloc) : parcours ~1,0 ms, copie ~0,28 ms, image 19,2 ms en moyenne ; parcours + copie ~ autant qu'en gxm43 (0,55 + 0,6).
- gxm49 : le parcours ne s'arrête sur les PRIM que tant que le pointeur de sommets est dans un grand bloc (32 Kio et plus) ; le type de sommet est suivi partout. PC : Compact 66-91 Kio, Silver Lake 88 Kio par liste ; empreinte RAM, rendu et captures identiques ; 0 lecture dans les trous ; parcours lent/rapide 0 écart.
- Vita gxm49 (course du joueur) : parcours + copie 1,07 ms/image (gxm43 1,17) ; image 19,1 ms, user_main 15,8 (trajets différents). Gardé.
- Mesure voitures (gxm49 + car_timers.txt, course du joueur, `out/remote/user_gxm49t`, 20 fenêtres) : sous-objets 1,27 ms/image (82 appels, 161 lots) dont contrôles 0,23, entrées des os (copie pour le cœur 3) 0,31, texture 0,20, records + reflet + état 0,52 ; objets 0,57. Les chronos (5 lectures d'horloge par appel, ~1 µs chacune) en font ~0,4 : ~0,9 ms réels pour les sous-objets, ~11 µs par appel répartis sur tout le chemin.
- Mesure gxm49m (course du joueur, `out/remote/user_gxm49m`, 33 fenêtres de 300 images en alternance normal / sans voitures / sans particules, 11 de chaque ; code de mesure retiré, diff dans `out/remote/measure_cycle.patch`) :

  | mode | image | user_main | décodage GL | enregistrement GL | fil GL au repos |
  |---|---|---|---|---|---|
  | normal | 19,5 | 14,4 | 7,5 | 8,1 | 1,8 |
  | sans voitures | 17,4 | 15,6 | 5,8 | 4,5 | 4,7 |
  | sans particules | 18,8 | 16,0 | 7,4 | 7,1 | 2,1 |

  Les voitures coûtent ~5,3 ms au fil GL (décodage 1,7 + enregistrement 3,6) et ~2,1 ms à l'image ; les particules ~1,1 ms au fil GL et ~0,7 ms à l'image. user_main ne baisse pas sans voitures (il monte même, trajets différents) : le cœur 0 ne limite pas l'image, le fil GL si. Sans voitures, 4 fenêtres sur 11 tiennent 60 i/s (16,4-16,7 ms).
- gxm50 (mesure du chemin des voitures, course du joueur Silver Lake, `out/remote/user_gxm50`, 24 fenêtres) : image 20,2 ms ; cœur 1 décodage 7,4 + enregistrement 8,2, attente du fil GL 2,6 ; fil GL occupé 15,1. Attentes GXM par image : alloc 0,65, fin de scène 0,62, swap 0,45, collect 0,21, début de scène 0,12 → le GPU ne limite pas, les deux fils CPU (cœurs 1 et 2) se partagent la limite. Voitures sur le cœur 1 : 5,66 ms/image = valeurs d'état 0,72 + avant le flush (maillage, sondes, os) 1,21 + flush 3,10 (cible 0,15, matrices 0,33, état de sommets + os 0,69, texture 0,71, autres états 0,86, enregistrement du dessin 0,34). Sur le fil GL : dessins de maillages 2,6 ms/image (55 simples 1,21, 44 avec os 1,39, ~26 µs chacun).
- gxm51 (chronos des dessins de maillages sur le fil GL, course auto Compact, ~66 dessins de voitures simples/image) : ~26 µs par dessin, répartis sans poste dominant (état GXM ~0,3 ms/image, programmes 0,2, flux 0,08, copie des uniformes 0,2, textures + dessin 0,25, synchro des uniformes 0,2, attributs 0,08 ; chronos compris). GXM : attentes du GPU ~0,4 ms/image en tout.
- gxm52-53 (maillages natifs envoyés directement au GXM, sans tableaux de sommets GL ; programme de sommets gardé par le maillage, 2 entrées : carrosserie + reflet ; Vita `no_mesh_direct.txt` coupe, `mesh_direct_ab.txt` alterne) : A/B auto Compact (`out/remote/auto53`) 24,7 → 22,4 µs par dessin (-0,14 ms/image pour 66 dessins), voitures affichées normalement, pas de plantage. Gain petit mais sans régression : gardé, actif par défaut. Le coût d'un dessin sur le fil GL est surtout dans GXM lui-même et les uniformes : moins de dessins ou moins d'uniformes, pas un chemin plus court.
- gxm54 (jeux de lumières mémorisés par leurs registres : les voitures changent le type de la lumière 0 pièce par pièce ; Vita `light_memo_ab.txt` alterne, `no_light_memo.txt` coupe) : PC exact (Silver Lake, hash 7fd7d64e5a5093ab, captures identiques ; 42 jeux repris pour 2 calculés par image). A/B auto Compact (`out/remote/auto54`, ~22 dessins de voitures/image, 10 jeux repris/image) : état de sommets 0,40 contre 0,40 ms/image, gain sous le bruit dans cette course, pas de plantage ni de régression. Gardé.
- gxm55 (modèles de voitures statiques sondés il y a moins de 30 images : pas sondés à nouveau ; les déformés restent hachés en entier ; Vita `car_mesh_trust_ab.txt` alterne, `no_car_mesh_trust.txt` coupe) : PC exact (même hash, captures identiques ; 76 modèles sur 85 non sondés). A/B auto Silver Lake (`out/remote/auto55`, 30-64 dessins/image) : « avant le flush » ~4,9 → ~3,3 µs par dessin (~-0,15 ms/image pour 94 dessins de la course du joueur), pas de plantage. Gardé.
- gxm56 (mesure : les chronos de détail des voitures, ~13 lectures d'horloge par dessin chronométré sur le cœur 1 et ~10 pour les parties GXM sur le fil GL, seulement avec `car_detail.txt` ; le dessin entier reste chronométré 1 sur 4) : PC exact (même hash, captures identiques). Course auto Silver Lake (`out/remote/auto56` contre `auto55`) : coût réel d'un dessin de voiture sur le cœur 1 35,7 µs (52,6 mesurés avec les chronos de détail), fil GL 18,7 µs (21,0). Les chiffres gxm50 étaient gonflés d'environ un tiers par la mesure elle-même ; les voitures font ~3,4 ms/image sur le cœur 1 dans la course du joueur, pas 5,7.
- gxm57 (mesure : l'échantillonneur de phases du cœur 1 compte à part les phases passées dans une voiture, 32 + phase) : course auto Silver Lake (`out/remote/auto57`, ~50 voitures/image, image 16,9 ms, attente du swap 6 ms : déjà à 60 voiture arrêtée). Voitures ~6,9 % des échantillons du cœur 1 : états 1,3, matrices 1,0, avant le flush 1,0, texture 0,7, enregistrement du dessin 0,7, valeurs d'état 0,7, kTexMap 0,5, état de sommets 0,4, reste ~0,6 : aucun poste dominant. PC (recherche `PSPRECOMP_BURNOUT_CAR_SAME`) : matrices reprises 62 fois sur 87 par image, les 25 autres sont de vraies nouvelles matrices.
- gxm57, course du joueur Silver Lake (`out/remote/user_gxm57`, 30 fenêtres) : image ~19-20 ms en course chargée ; cœur 1 décodage ~11 + enregistrement ~4,5 ; fil GL occupé 14-18 ; user_main (cœur 0) 15-18 : les trois cœurs sont près de la limite. Voitures ~200 dessins/image (150 avec os, en groupes), 5 ms/image sur le cœur 1 (~25 µs par dessin). Profil des voitures (échantillons) : avant le flush 3,0 (os, groupes, sondes), états 1,1, état de sommets 1,0, os/uniformes 0,9, texture 0,9, matrices 0,7, valeurs d'état 0,65, enregistrement 0,65.
- gxm58 (état d'un dessin de voiture mémorisé : uniformes, mélange, profondeur, stencil, culling, programme, par tous les registres et entrées que lit la partie état du flush ; la texture reste liée et vérifiée ; Vita `car_state_memo_ab.txt` alterne, `no_car_state_memo.txt` coupe) : PC exact (Silver Lake hash et captures ; Compact avec/sans identiques, même hash). Repris 81 sur 87 par image (Silver Lake), 82 sur 100 (Compact). Mesure Vita à venir.
- gxm59 (modèles de voitures fusionnés, en groupes avec os : sondes sautées pendant kCarTrustFrames, même interrupteur que gxm55) et gxm60 (hash de l'uniforme des os = compteur d'écritures au lieu de jusqu'à 864 octets hachés par dessin ; seule l'empreinte des gabarits le lit) : PC exacts (Silver Lake, Compact). Les courses auto n'ont pas de voitures avec os : mesure dans une course du joueur.
- gxm58/gxm61 (mémoire de l'état des dessins de voitures ; gxm61 : aussi avec les régions serrées de la Vita) : PC exact, mais A/B auto Silver Lake (`out/remote/auto61`, 15 fenêtres par côté) : 38,1 µs par dessin avec contre 34,7 sans : RÉGRESSION (clé de ~45 registres + table de 64 entrées de ~300 octets : plus cher que recalculer). Annulés (reverts b849b33, fd302fb). gxm62 = gxm60 + annulation : course auto `auto62` 36,1 µs par dessin, image correcte.
- gxm62, course du joueur Silver Lake (`out/remote/user_gxm62`, fenêtres à plus de 100 voitures : 18 contre 23 pour gxm57) : voitures 25,0 → 22,3 µs par dessin sur le cœur 1 (-11 %, ~-0,5 ms/image à 190 dessins ; modèles non sondés 84 → 178/image grâce à gxm59) ; image 20,1 → 19,6 ms, décodage + enregistrement 16,2 → 15,2, fil GL 16,0 → 16,0, user_main 15,9 → 15,3 (courses différentes : à prendre comme tendance). Pas de plantage.
- gxm63, course du joueur Silver Lake (`out/remote/user_gxm63`, 20 fenêtres à plus de 100 voitures) : os des voitures tous faits par le cœur 3 à temps (151 par image, 0 en retard) ; voitures 22,7 µs par dessin sur le cœur 1 (comme gxm62). Image 20,2 ms. Charge par cœur : cœur 0 95-97 % (user_main 15,8 + SND 0,8 + interruptions 1,5 + autres 0,5 ≈ 19 ms/image), cœur 1 84-93 % (le fil de décodage a 1-3 ms d'attente par image), cœur 2 66-78 %. C'est maintenant le cœur 0 (code du jeu) qui limite l'image.
- gxm64 (mesure `read_cut_ab.txt`, courses auto Silver Lake, voiture arrêtée, `out/remote/cut64a`, `cut64b`) : 1 = sans sondes de textures (0 Kio contre ~140 Kio/image) : `user_main` 7,4-7,9 avec comme sans (14 fenêtres par côté) ; 2 = palettes non recopiées : `user_main` 9,6-10,0 avec comme sans. Ni les sondes de textures ni les palettes ne ralentissent le cœur 0 : écartés. (Voiture arrêtée : `user_main` ~7,5-10 ms contre ~15,8 dans la course du joueur.)
- gxm64 + `decode_skip_ab.txt`, course du joueur Silver Lake (`out/remote/user_skip64`, 11 fenêtres normales, 11 sautées après le départ) : fenêtres normales `user_main` ~16,2 ms (14,5-18,0), image ~19,4 ; fenêtres sautées (rien d'enregistré ni de dessiné, cœur 2 ~2 %, le décodage marche encore les listes) `user_main` ~13,9 ms (11,1-15,3), interruptions ~1,4, cœur 0 à 95-99 %, image 15,5-18,4. Le dessin entier (enregistrement + fil GL + GPU) ne coûte au jeu que ~2,3 ms ; même sans aucun dessin, le cœur 0 reste plein dans les passages chargés. Le 60 i/s à Silver Lake chargé passe par le code du jeu lui-même.

## gxm65-66 : noms et bandes 2D écrits à la main (2026-11-28 soir, projet passé sur Z:)

- gxm65 : `0x08A39C48` (identifiant de nom 64 bits -> 12 caractères, base 40), trois divisions 32 bits par une constante par caractère au lieu de deux appels libgcc 64 bits. Vita `no_native_name.txt`, PC `PSPRECOMP_BURNOUT_NATIVE_NAME=0` coupent.
- gxm66 : `0x08A60B38` (regroupeur de bandes 2D : HUD, texte), à la main pour les appels sans vidage du tampon (~75 %), le code du jeu pour les autres. Vita `no_native_strips.txt`, PC `PSPRECOMP_BURNOUT_NATIVE_STRIPS=0` coupent.
- PC (`out/pc-z`), courses normales sans/avec les deux : Compact empreinte 8ab7f406df980b4c des deux côtés, 5/5 captures identiques ; Silver Lake 7fd7d64e5a5093ab des deux côtés, 4/4 captures identiques.
- Mode contrôle (`NATIVE_CHECK` + `CHECK_ALL`) : 0 écart, mais **les courses s'arrêtent au choix des voitures** (vblanks 1257 et 1737, « No recompiled function registered at 0x08BEBF50 ») : le contrôle n'a couvert que les menus (noms 12 288 appels, bandes ~4 000). Cause probable (session burnout-legends-c2) : le contrôle des bandes rappelle la fonction depuis son crochet d'entrée (`loop_call`). Correction en cours chez burnout-legends-c2, dans un worktree à part. Le mode contrôle plantait déjà vers le vblank 2400 à 0x08842A3C, même avec les deux fonctions coupées (défaut plus ancien, pris aussi par burnout-legends-c2). Les messages des commits gxm65/66 surestiment la couverture du contrôle : ce paragraphe fait foi.
- Vita gxm66 (nuit du 28 au 29, sans le joueur) : installée (copie vérifiée à l'octet). Pas de plantage sur deux courses automatiques Éliminateur Silver Lake de 130 s (avec et sans les deux fonctions), une dizaine de démarrages et la navigation des menus. Ces deux courses ne se comparent pas : la voiture est restée à l'arrêt (dans la sauvegarde chargée par les scripts, Croix accélère, pas R ; Sport et Super y sont bloquées) et les épreuves différaient (4 voitures contre 2). `user_main` 10,6 avec contre 8,1 sans, à ne pas lire comme un écart (gxm63, même script : 9,9).
- Road Rage Silver Lake (C3_V1) atteint à la main : Course simple > Road Rage > États-Unis > Silver Lake Normal > Coupé Type 3, Croix tenue (script `rr3.sh`, recommence si le circuit chargé n'est pas C3_V1). Les courses avec/sans n'ont pas pu être faites : en arrêtant mes séries, leurs scripts enfants ont continué (TaskStop n'arrête pas les enfants d'un script bash sous Windows) ; jusqu'à trois séries pilotaient la Vita en même temps (jeu fermé et relancé, touches doublées). Un gel dans le menu principal vu à ce moment-là vient très probablement de là (non reproduit en deux essais seuls). Ensuite le FTP de la Vita ne répondait plus (connexion acceptée, aucune réponse), le port de commandes répondait encore : courses à refaire après un redémarrage de la console.
- Mode contrôle réparé (burnout-legends-c2, commits 63e577d et 8bcdee9 repris ici) : `full_check_start` n'avait qu'une copie de la RAM, et le contrôle des bandes, appelé depuis la version à la main des sous-objets, l'écrasait. Un contrôle imbriqué exécute maintenant le code du jeu. Les bandes sont comparées à leur bloc de retour (crochet `0x08A60F5C`), et non plus en rappelant la fonction. Courses de contrôle complètes (4800 vblanks), 0 écart partout sauf la visibilité (uniquement les cas laissés exprès au découpage par le GPU) : Compact (bandes 32768 appels sur toute la RAM, sous-objets 1024, noms 16384, effet des roues 8192) et Silver Lake C3_V1 (`wt-check/out/c11`, mêmes nombres, particules 64). Ce paragraphe remplace la réserve du contrôle au-dessus.
- gxm67 = gxm66 + ces deux corrections (hors mode contrôle : un appel de crochet de plus, qui revient aussitôt, par appel des bandes). PC `out/pc-z` : Silver Lake 7fd7d64e5a5093ab, 4/4 captures identiques à gxm66 ; Compact 8ab7f406df980b4c, 5/5 identiques. La cible Vita sans GXM (`eboot.bin`) ne compile plus (`SceCtrlData`, `SyncMutex` : en-têtes inclus seulement pour les cibles GL/GXM) ; c'est sans rapport avec ces commits et cette cible n'est pas livrée. `eboot_gxm.bin` compile.
- Course du joueur gxm66 (matin du 29, Road Rage Silver Lake C3_V1, les deux fonctions actives, `out/remote/user_gxm66`) : pas de plantage. 26 fenêtres : image 18,8 ms (médiane 18,5), `user_main` 14,9 (médiane 15,2) ; gxm63 avec le même calcul : 20,0 / 16,1 (24 fenêtres), gxm62 : 19,3 / 15,2. Pas de régression visible ; trajets différents : à lire comme une tendance, pas comme un gain.
- gxm67 installé sur la Vita (copie vérifiée à l'octet).
- Course du joueur gxm67 (Road Rage Silver Lake C3_V1, `out/remote/user_gxm67`) : pas de plantage. 20 fenêtres : image 19,6 ms (médiane 19,3), `user_main` 16,1 (médiane 15,9), entre gxm66 (18,8 / 14,9) et gxm63 (20,0 / 16,1). gxm67 ne change en jeu qu'un appel de crochet qui revient aussitôt par appel des bandes : l'écart avec gxm66 vient du trajet, comme celui entre gxm62 et gxm63. gxm65-67 validés sur la Vita.

## gxm68 : matériaux des objets posés tous à la main (étape 2, 2026-11-29 matin)

- `0x0884CA3C` (matériau d'un objet posé) laissait au code du jeu les modèles avec le drapeau 0x200 : la fin du brouillard y vient du `floorf` du jeu (`0x08A96310`, newlib). Celui-ci est maintenant porté registre par registre, drapeau de comparaison du FPU compris : le premier essai l'oubliait, et le contrôle a trouvé 409 écarts `fcr31` sur 16 384 appels.
- PC (`out/pc-z`) :
  - course de contrôle Silver Lake (`NATIVE_CHECK` + `CHECK_ALL`, `out/chk68_sl`) : matériau 16 384 appels, 0 écart ;
  - courses normales identiques à gxm67 : Silver Lake 7fd7d64e5a5093ab (4/4 captures identiques), Compact 8ab7f406df980b4c (5/5) ;
  - par `passe_piste` à Silver Lake : 300 → 0 appels du matériau au code du jeu, 2 327 → 2 627 à la main (6,2 contre 0,5 µs par appel sur PC).
- Vita : gxm68 installé (copie vérifiée à l'octet). Mesure à venir.
- Course du joueur gxm68 (Road Rage Silver Lake C3_V1, `out/remote/user_gxm68`) : pas de plantage. 20 fenêtres : image 19,3 ms (médiane 19,2), `user_main` 15,5 (médiane 15,6) ; gxm67 : 19,6 / 16,1, gxm66 : 18,8 / 14,9. Pas de régression (trajets différents). gxm68 validé, étape 2 close.

## gxm68prof : où part le temps de `passe_piste` (course du joueur, 2026-11-29 matin)

- Version de mesure : gxm68 + étiquettes de blocs dans les unités recopiées et dans `native_funcs.cpp` (dont la conversion de `passe_piste`). La bibliothèque étiquetée du 26/11 (`out/vita-prof-gen`) ne se lie plus : son corpus contient le correctif des tours (`burnout_race_options_built`, absent de cette branche). Le reste du code du jeu n'est donc pas étiqueté et compte pour le dernier bloc étiqueté avant lui. Dossier `out/vita-prof-z` ; échantillons dans `out/remote/user_gxm68prof` (`blocks.txt`, script `out/remote/scripts/blocks.py`).
- Road Rage Silver Lake C3_V1, 22 fenêtres de course, 49 494 échantillons ; image 20,1 ms (médiane 19,7), `user_main` 16,5. Blocs 0x08A33000-0x08A36000 : 5,1 %. Sans 0x08A34D24 (retour de 0x08A34C24 : c'est le temps d'un appelant non étiqueté), `passe_piste` pèse ~4,2 %, soit ~0,85 ms par image :
  - 0x08A357CC 1,31 % : appel du test de visibilité 0x08A40238, déjà à la main ;
  - 0x08A35F84 / 0x08A35554 0,39 / 0,27 % : copies de matrices VFPU par instance ;
  - 0x08A345D0 0,25 % : dessin par instance ;
  - le reste est étalé, moins de 0,2 % par bloc.
- Lecture : dans la conversion mécanique, ~0,6 ms par image restent hors du test de visibilité. Une réécriture à la main retirerait, au mieux, de l'ordre de 0,2-0,3 ms par image : c'est ce qu'ont donné les particules, 1,45 → 1,05 ms. gxm68 remis sur la Vita.

## gxm69 : blocs de matrices de `passe_piste` à la main (2026-11-29 matin)

- Les quatre blocs « matrice du tronçon × matrice de la caméra » de `passe_piste` (0x08A353CC, 0x08A35554, 0x08A35D60, 0x08A35F84) avaient le même modèle, aux adresses près. La conversion les faisait passer instruction VFPU par instruction VFPU (lv.q, vmov, les colonnes w mises à 0 0 0 1 par un vmov avec préfixe F040, vmmul, sv.q). Ils sont maintenant un calcul flottant direct, qui laisse chaque voie VFPU, chaque préfixe et chaque mot de pile comme le jeu, en gardant l'ordre de somme du vmmul.
- PC :
  - contrôle : le bloc converti tourne d'abord, puis la version à la main repart du même état ; 8 192 blocs comparés, 0 écart ;
  - courses normales identiques à gxm68 : Silver Lake 7fd7d64e5a5093ab (4/4 captures), Compact 8ab7f406df980b4c (5/5).
- Vita :
  - remplissage du segment de code +0x700 : vita-elf-create plantait, le segment finissait à 0x980 dans sa page ;
  - un premier envoi a installé, à tort, l'eboot gxm68 sous le nom gxm69 : le script copiait même quand la compilation échouait.
- Course du joueur gxm69 (Road Rage Silver Lake C3_V1, `out/remote/user_gxm69`) : pas de plantage. 19 fenêtres : image 18,3 ms (médiane 18,2), `user_main` 14,1 (médiane 15,1) ; gxm68 : 19,3 / 15,5. Le gain attendu (~0,1 ms) est sous le bruit d'une course à l'autre : on retient seulement l'absence de régression.

## gxm70 (mesure) : temps du fil GL par type de dessin (2026-11-29)

- Compteur ajouté, un dessin sur 16 chronométré comme les totaux. Types : 0 sommets dans la mémoire du jeu (tronçons de piste natifs, lots en place), 1 sommets copiés dans l'image (2D, particules…), 2 maillage natif, 3 maillage natif avec os (voitures). PC : Silver Lake 7fd7d64e5a5093ab, 4/4 captures identiques.
- Fil de décodage dans les passages chargés de la course du joueur gxm69 (11 fenêtres à plus de 100 voitures) : ~25 % hors décodage et ~10 % à attendre le fil GL, voitures ~9 %. Ce n'est pas lui qui limite. Le fil GL y est occupé 15-18 ms pour 450-650 dessins.
- Course automatique Road Rage Silver Lake C3_V1 (`out/remote/auto70`, scripts corrigés : chemins avec espace) : pas de plantage, image 16,9 ms. La voiture reste à 0 km/h même avec Croix et R tenus : le maintien d'un bouton par vitacompanion n'agit pas en course (déjà noté le 24/11). Fenêtre type (384 dessins, fil GL occupé 13,8 ms) :

| type | dessins/image | ms/image | dont jusqu'à l'envoi des sommets |
|---|---|---|---|
| mémoire du jeu | 278 | 6,4 | 2,5 |
| copie dans l'image | 17 | 1,1-1,3 | 0,2 |
| maillage natif | 53-69 | 1,1-1,5 | 0,2 |
| maillage avec os | 34 | 1,0 | 0,1 |

- Dans cette fenêtre, 224 des 278 dessins « mémoire du jeu » sont des morceaux de tronçons natifs (« native track : pieces 410, drawn 224, 2,31 ms » au décodage), à ~23 µs chacun sur le fil GL. **Plus gros poste du fil GL : les dessins de la piste**, nombreux et petits. Piste suivante, à mesurer d'abord dans une course du joueur : regrouper ces morceaux statiques en moins de dessins, préparés une fois (données fixes à nous, à la Doro).
- **Course automatique qui roule** (`out/remote/auto70r`) : vitacompanion ne fait pas tenir un bouton en course (Croix seule, Croix + R : 0 km/h). Le script de touches du jeu, lui, fonctionne : `auto_race.txt` + `race.txt` (`hold 120 126 START`, `hold 6000 99999 R`). Dans la sauvegarde chargée (celle de LB, venue de sa PSP), c'est **R** qui accélère ; Croix tenue par le même script : 0 km/h (`auto70s`). Le mode auto_race arrête le jeu à 9000 vblanks, soit ~40 s de conduite. La voiture roule, percute du trafic et un ralenti de crash s'affiche.
- Fenêtres où la voiture roule (gxm70, Coupé Type 3) : image 16,5-22,8 ms ; `user_main` 12,7-17,4 ; fil GL occupé 12,7-16,2 ms. Sa part « mémoire du jeu » (la piste) : 160-360 dessins, 4,6-7,6 ms ; « copie dans l'image » : jusqu'à 200 dessins, 3,4 ms, dans les fenêtres de crash (débris, particules). En comptant ~2 ms d'interruptions et de son en plus de `user_main`, le cœur 0 dépasse le fil GL dans 8 fenêtres sur 11 : **le cœur 0 reste la première limite**, le fil GL la seconde (fenêtres sans crash, piste chargée).
- Côté cœur 0, le plus gros poste hôte du profil gxm68prof est `sceGeListEnQueue` (0xAB49E76A) : 9,8 % du temps du fil du jeu, ~2 ms par image.
- Course automatique qui roule avec `gl_detail.txt` (`out/remote/auto70d`). Les chronos détaillés gonflent le fil GL : image 25,7 ms, ne pas comparer. Fenêtre type : ops du fil GL `Draw` 12,45 ms (338), `PlayNative` 11,09 ms (10 tronçons, 140 morceaux dessinés sur 238), `Uniform4` 1,18 (749), `BindTexture` 1,05 (160), `UniformMatrix` 0,93 (509), `Enable`/`Disable` 1,2 (244), `UseProgram` 0,61 (94). Le jeu des tronçons natifs passe en entier par les ops GL génériques (état renvoyé à chaque morceau) : c'est la cible de l'« état préparé une fois par morceau ».

## gxm71-73 (mesure) : phases du fil GL échantillonnées (2026-11-29)

- Le fil d'échantillonnage note toutes les 1 ms où en est le fil GL. Phases : 0 autres ops et attentes, 1 entrée du dessin, 2 sonde de la géométrie, 3 liaison, 4 programme et uniformes, 5 dessin GXM, 6 rejeu des tronçons hors dessins, 7 maillage natif, 8 dessin par le chemin GL, 9 copie en mémoire de travail.
- gxm71 ne voyait que l'inactivité : l'échantillonneur, moins prioritaire que le fil GL sur le cœur 2, ne tournait que quand celui-ci attendait. gxm72 le passe au-dessus (priorité 0x100000F0). gxm73 ajoute les phases 7 à 9. PC inchangé : Silver Lake 7fd7d64e5a5093ab, 4/4 captures.
- Course automatique qui roule gxm73 (`out/remote/auto73`), moyenne des 12 fenêtres de course : chemin GL 20 %, rejeu des tronçons 12 %, maillages natifs 10 %, sonde 9 %, entrée 6 %, copie 2 %, reste 41 %. Le chemin GL (attributs, uniformes, appel de dessin) est le plus gros poste.

## gxm74 : morceaux de piste en dessin GXM direct (2026-11-29)

- Les dessins statiques en tampons GPU (morceaux de tronçons, lots en place) passent directement au moteur GXM maison, comme les maillages natifs depuis gxm52 : plus de tableaux de sommets GL, le programme de sommets ajusté est gardé par la géométrie. Vita `no_static_direct.txt` le coupe, `static_direct_ab.txt` alterne par 300 images.
- PC : inchangé (le chemin ne compile que pour la Vita), Silver Lake 7fd7d64e5a5093ab, 4/4 captures identiques.
- Courses automatiques qui roulent, avec et sans (`out/remote/auto74_on`, `auto74_off`) : pas de plantage, ~2 500 dessins directs par seconde. Moyenne des 12 fenêtres :

| phase | gxm74 coupé | gxm74 |
|---|---|---|
| chemin GL (8) | 21,3 % | 11,0 % |
| programme + uniformes + dessin GXM (4+5) | 0 % | 8,2 % |
| fil GL occupé | 62,8 % | 59,5 % |
| fil GL occupé, ms/image (11 fenêtres de conduite) | 15,4 | 14,6 |

- Gain ~0,8 ms du fil GL, du même ordre que l'écart d'un trajet à l'autre. Le coût ne disparaît pas : il passe dans le dessin GXM lui-même (état, uniformes, appel). Piste suivante : préparer une fois par morceau l'état et les uniformes fixes.
- Rendu vérifié sur la Vita (`out/remote/auto74_cap`, script `rr3s.sh` : 6 captures pendant la conduite) : route, rails, arbres et voitures corrects, pas de trou dans la piste ; 30 000-40 000 dessins directs par fenêtre de log, pas de plantage. gxm74 reste actif par défaut.

## Piste regroupée réessayée avec le moteur GXM maison (gxm74, 2026-11-29)

- Coût par dessin mesuré d'abord (gxm73-74) : le dessin GXM d'un morceau (`draw` de `gxm_gl.cpp` : programmes, flux, uniformes, textures, `sceGxmDraw`) coûte ~4,5 µs, surtout dans les appels GXM eux-mêmes. Il n'y a presque plus rien à préparer une fois par morceau : le rejeu en delta (état déjà laissé par le morceau d'avant) et le filtre d'état (tex103) le font déjà. Le levier restant serait de faire moins de dessins.
- Le regroupement (tex36-48) tourne tel quel sur le moteur maison, qui fournit `vglAlloc` et `vglBufferData`. Course automatique qui roule avec `merge_track_ab.txt` (`out/remote/auto74_merge`) : pas de plantage, mais toujours pas de gain.
  - Fenêtres actives : 160-300 morceaux par image passent par le regroupement, mais les groupes ne rassemblent presque rien. Par exemple 48,8 morceaux regroupés pour 48,8 dessins de groupe ; au mieux 196 pour 165. Il y a 4 à 18 vidages par image.
  - Le rejeu des tronçons monte à 26-50 % des échantillons du fil GL (7-12 % dans les fenêtres inactives). Le fil GL est occupé 10-19 ms dans les fenêtres actives et 15-16 ms dans les inactives.
- **Le regroupement reste coupé.** Retour à l'ordre de `CLAUDE.md` : alléger le cœur 0 (séquenceur de son, envoi des listes GE), qui reste la première limite.

## Profil du cœur 0 avec toutes les unités étiquetées (gxm74, 2026-11-29 soir)

- Le « bloc » 0x08A3B8AC (5,4 % dans gxm68prof) n'était pas chaud. C'est la sortie de 0x08A3B7E8, appelée par `collision_sphere_decor` 0x08A3C868, dans l'unité 0142 qui n'était pas étiquetée : tout ce qui suivait était compté sur cette sortie. Avec l'unité 0142 étiquetée, elle pèse 5,9 % en tout, sans fonction au-dessus de 1,8 %.
- Correctif : en fin de course automatique, `write_profile` réécrivait le fichier avec la seule dernière fenêtre (9c7b5c9).
- Version de mesure complète : 165 unités étiquetées (`out/overrides/vita_prof_all`, script `label_unit.py`, une étiquette par entrée), sans 0045 ni 0051 (le corpus `gen_opt16` y contient le correctif des tours, que la cible ne lie pas). Eboot : `out/remote/eboot_gxm74profall.bin`. Compilation : 13 min.
- Course automatique qui roule (`out/remote/profall`, 8 fenêtres de conduite) : le cœur 0 attend ~27 % du temps (vblank 14,6 %, `sceKernelDelayThread` 7,7 %, sortie audio 5,2 %). Ensuite : `eeeeeeee` (code repris après un import, jusqu'à l'entrée suivante) 12,6 %, `sceGeListEnQueue` 9,8 %, puis un profil plat (`passe_piste` 2,9 %, 0x08847F24 2,8 %, 0x088525C0 2,5 %, 0x08A63190 2,5 %…).
- Une course automatique ne remplit pas le cœur 0 : pour choisir les fonctions à écrire à la main, il faut ce profil dans la course du joueur.

## Profil du cœur 0 dans la course du joueur, toutes unités étiquetées (gxm74profall, 2026-11-29 soir)

- Course du joueur Silver Lake (`out/remote/user_profall`, 22 fenêtres de course, 39 617 échantillons) : `user_main` 15,9-19,7 ms (16,5 en général), SND 0,8-1,0, interruptions 1,2-1,8 ms/image. Le cœur 0 n'attend presque plus (pas de vblank dans les premiers postes).
- Imports 27,7 %, code du jeu 71,4 % réparti sur **3 161 étiquettes** : les 5 premières font 21,7 %, les 20 premières 33,9 %, les 200 premières 51,9 %. **Profil plat** : il n'y a pas de fonction du jeu encore traduite qui pèse lourd.
- Premiers postes : `sceGeListEnQueue` 14,2 % échantillonné (1,1-1,5 ms/image mesuré : parcours 0,7-1,0 + copie 0,3 ; le reste de l'échantillon est le code repris après l'interruption jusqu'à l'étiquette suivante), `passe_piste` 0x08A352E8 5,4 % (native), `dessin_sous_objet` 0x08842A84 4,7 % (native), 0x08A63190 4,7 % (retour de l'enveloppe 0x08A63180 → 0x08A63984 : c'est la suite de ses appelants, sans étiquette), `dessin_objet` 0x088439BC 3,75 % (native), 0x8EB9EC49 3,6 % (même effet : 0,05-0,12 ms mesuré), 0x08847F24 3,1 %, sortie audio 2,8 %, 0x08855C58 2,0 %, bandes 2D 0x08A60B38 2,0 %, mélangeur du son 0x08A75DE4/0x08A76B1C/0x08A76F98 ~2,3 %.
- Les postes lourds qui restent sont déjà à nous (natifs ou hôte). Pistes concrètes pour le cœur 0 : la mise en file des listes (~1,3 ms, mais le parcours doit rester synchrone : le jeu remplit les sources des transferts juste après la mise en file, cf. `ge_front_sync`), le fil SND (~0,9 ms, plus le mélangeur), puis le paquet d'image de Doro qui supprimerait parcours, copie et mots GE.

## gxm75-79 : paquet d'image de Doro, premiers lots (particules, quads 2D, marques de pneus), 2026-11-29 soir

Décision de LB : pas de validation PC pour ce chantier, essais directs sur la Vita (course du joueur, Silver Lake).

- Recherche PC (`PSPRECOMP_BURNOUT_LIST_REPORT`, fd6a371) : une liste de course fait ~340 Kio mais ~3 300 mots de commandes ; le reste est le bloc des particules (143 Kio), un bloc de 159 Kio où 134 quads de 4 sommets (texte) sont rangés, l'effet des roues (12 Kio) et les blocs de 4 Kio des vidanges du tampon 2D. Piste et voitures sont des sous-listes fixes appelées.
- Mécanique (`frame_packet.hpp`, 90b8604) : un producteur natif sur le cœur 0 écrit commandes et sommets dans une entrée à nous (anneau de 1 024, attente seulement si l'entrée n'est pas encore lue) ; la liste du jeu garde un NOP (0x00E00000 | numéro) et la BASE que le jeu laissait. Le fil des listes (cœur 3) déplie l'entrée à la place du NOP dans `forward_run`, les sommets lus à l'adresse fictive 0x0B000000 + décalage (`shadowed`) : le décodeur voit les mêmes commandes et enregistrements qu'avant, rien de cela n'est dans la mémoire du jeu. Vita `no_packet.txt` coupe tout.
- Lots : gxm75 particules natives ; gxm77 vidange du tampon 2D 0x08A620F8 à la main pour les états sans appel à 0x08A63984 (dont l'état 2 du HUD ; tables 0x08AAE780/0x08AAE7A8) ; gxm79 marques de pneus (sommets aussi depuis le fil du cœur 3). Chaque producteur note le début de son bloc vidé ; la copie à la mise en file laisse de côté un bloc noté vers lequel rien ne pointe (gxm76-79 ; gxm75-78 gardaient la marge de 32 Kio du bloc des particules, gxm76-77 à cause d'un VADDR réécrit après le NOP).
- Rendu : particules, HUD et traces normaux d'après LB (gxm75, gxm78). Pas de plantage. Paquet : ~174 000 entrées par course, 0 attente, 0 écrasée, 0 NOP perdu, pas de désynchronisation du décodeur.
- Mise en file (fenêtres de course avec `user_main` ≥ 12 ms, moyennes) :

| course | fenêtres | user_main | interruptions | mise en file | parcours | copie | Kio copiés |
|---|---|---|---|---|---|---|---|
| gxm74profall (`user_profall`) | 22 | 17,15 | 1,52 | 1,32 | 0,83 | 0,37 | 78 |
| gxm78 (particules + 2D) | 25 | 16,92 | 1,36 | 1,16 | 0,69 | 0,33 | 78 |
| gxm79 (+ roues, blocs vidés hors copie) | 25 | 16,75 | 1,08 | 0,88 | 0,50 | 0,27 | 58 |

- Gain ~0,3-0,45 ms de cœur 0 sur la mise en file (le parcours ne suit plus les PRIM des particules dans leur bloc). `user_main` dans le bruit d'un trajet à l'autre. Reste dans la liste : ~3 300 mots de commandes, les quads du texte (bloc de 159 Kio, ~4 Kio copiés), les émetteurs du jeu (0x08A63984, 0x08A63048).

## gxm80-82 : émetteur des textures à la main, blocs des marques de pneus hors copie (2026-11-29 nuit)

- gxm80 : 0x08A63984 (mots de texture : TBW/TBP/TSIZE par niveau, TPSM, TMODE, TMAP, TFLT, TME, TFLUSH, palette T4/T8 ; texture courante en 0x08BB5340) écrit à la main, crochet sur l'étiquette (les sauts internes de l'unité 0151 y passent : 0x08A63180, 0x08A63048, la vidange 2D). Vita `no_native_tex.txt` coupe. Mode contrôle PC (Silver Lake) : 512 appels comparés, mémoire entière et registres, 0 écart. 0x08A63048 n'est qu'une enveloppe (indice de palette u8 +177, puis 0x08A63180).
- Course du joueur gxm80 (`user_gxm80`, 22 fenêtres) : `user_main` 17,12, mise en file 1,00, parcours 0,55, 64 Kio ; dans l'écart d'un trajet à l'autre par rapport à gxm79. Textures normales d'après LB. Course automatique (`auto80`) : 5 captures correctes, pas de plantage.
- gxm81 : un début de bloc noté vaut jusqu'à 64 octets dans le bloc (la réserve des marques de pneus commence alignée après le JUMP ; PC `PSPRECOMP_BURNOUT_SKID_HAND=1 PSPRECOMP_BURNOUT_PARTICLES_HAND=1` pour retrouver les natifs de la Vita : le bloc des particules sortait déjà à 0, celui des marques gardait 32 Kio). Course automatique (`auto81`) : fenêtres calmes ~30 Kio copiés par liste (gxm79 ~58) ; certaines fenêtres 115-145 Kio (accidents ?), à expliquer.
- gxm82 (mesure) : Vita `list_report.txt` imprime les blocs des listes dont la copie garde 96 Kio ou plus.
- Les « enregistrements de voitures perdus » (jusqu'à ~5 par image dans certaines fenêtres) existent déjà dans gxm74 : pas une régression du paquet.
- Retour en arrière : `bash out/remote/scripts/installe.sh gxmNN` remet un eboot gardé (`out/remote/eboot_gxmNN.bin`) et vérifie sa taille sur la Vita.
- gxm83 (sonde limitée aux listes de l'image en course, `auto83`) : les grosses copies (101-149 Kio, en fin de course automatique, `user_main` 17-18 ms) viennent de **4 blocs de 25 616 octets** gardés en entier (~100 Kio), remplis de bandes de 4 sommets au type 0x101 (comme les marques de pneus), ~200 dessins par bloc, sous le seuil de suivi des dessins (32 Kio). Le bloc des particules n'y garde que 0,5-7 Kio (particules du jeu au type 0x800102), celui des marques natives 0.
- gxm84 (suivi des dessins dès 16 Kio, `auto84`) : copie 101-149 → 79-88 Kio, mais parcours 0,83-1,09 → 1,51 ms : mise en file ~1,2-1,6 → ~1,8 ms dans ces fenêtres. **Régression, annulé** (4571779) ; gxm83 reste la référence. Piste : trouver le producteur de ces blocs (autre chemin des marques de pneus ?) et le passer au paquet plutôt que suivre ses dessins.
- Nuit : boucle de courses automatiques `out/remote/scripts/nuit.sh BUILD N` (s'arrête avant une course tant que `out/remote/pause_vita` existe, pour les autres sessions) ; journal `out/remote/nuit.log`.
- Producteur des blocs de 25 616 octets : le système d'effets 0x08852844 (4 appels par image), qui écrit par 0x088523E8 : couleur 0x55/0x58, BASE, VTYPE 0x12000101, PRIM 0x04040004 par quad (sommets de 8 octets). Il ne tourne qu'en conversion mécanique (`fx_08852844`, tex127). Prochain lot du paquet : 0x088523E8 écrit à la main (~600 lignes traduites, VFPU), sommets et mots dans une entrée, bloc noté vide.
- Nuit du 29 au 30/11 : 16 courses automatiques (deux séries de 8, la seconde 00 h 18 - 00 h 56) ; première série : qui roulent sur gxm83 (`out/remote/nuit1`-`nuit8`, 23 h 25 - 00 h 18, entrecoupées de créneaux Dominator et Paradise) : 8/8 terminées, 0 désynchronisation, paquet 67 000-84 000 entrées par course, 0 attente, 0 écrasée, 0 NOP perdu.
  Seconde série (`nuit_s2_1`-`8`) : 8/8 terminées, 0 désynchronisation, 69 000-86 000 entrées, 0 attente, 0 perte.

## gxm83 : course du joueur (2026-11-30 matin, `out/remote/user_gxm83`)

- Rendu normal, pas de plantage ; paquet 143 360 entrées, 0 attente, 0 écrasée, 0 NOP perdu.
- Même calcul pour les trois courses (fenêtres après l'ouverture de la course, `user_main` ≥ 12 ms ; script `out/remote/scripts/enqueue.py`, chiffres un peu différents du tableau gxm74-79 plus haut, calculé autrement) :

| course | fenêtres | user_main | interruptions | mise en file | parcours | copie | Kio copiés |
|---|---|---|---|---|---|---|---|
| gxm74profall (`user_profall`) | 19 | 16,54 | 1,48 | 1,16 | 0,78 | 0,38 | 91 |
| gxm79 | 21 | 16,30 | 1,08 | 0,77 | 0,48 | 0,29 | 69 |
| gxm83 | 17 | 15,71 | 0,89 | 0,57 | 0,42 | 0,15 | 41 |

- Mise en file 1,16 → 0,57 ms (moitié), copie 91 → 41 Kio par liste. Image moyenne 18,8 ms (gxm79 19,5, gxm74profall 19,8 ; ±1 ms de trajet). gxm83 reste la référence ; prochain lot : 0x088523E8 à la main.

## gxm85 : quads d'effets 0x088523E8 à la main, dans le paquet (2026-11-30 matin)

- `profiles/burnout/host/effects_native.cpp` : 0x088523E8 (appelé 4 fois par image par 0x08852844 : 200 éléments de 4 particules, un quad tourné vers la caméra par particule vivante) écrit à la main, même arithmétique que le code du jeu, lane par lane (f2i et i2c/i2s comme le runtime). Crochets (patch_native.py) : saut à l'entrée (unité 0019) et point de retour 0x08852938 (contrôle).
- Paquet : sommets dans une entrée, un VADDR, couleurs seulement quand elles changent, un VTYPE ; dans la liste, un NOP et le BASE ; le bloc de 25 616 octets est noté vide.
- Contrôle sur la Vita (`fx_check.txt`, `out/remote/fxcheck85`) : 4 096 appels comparés au code du jeu (sommets, mots, curseur de liste), **0 écart**, ~150 quads par appel.
- Course automatique (`auto85` contre `auto83`, `scripts/enqueue.py`) : mise en file 0,90 → 0,58 ms, copie 63 → 34 Kio par liste ; plus grosses copies 101-149 → 40-59 Kio. Paquet : 0 attente, 0 perte. Rendu normal sur les captures (étincelles, effets).
- Retour en arrière : `no_fx_hand.txt` (Vita) coupe ; `installe.sh gxm83`.
- Course du joueur gxm85 (`user_gxm85`, 17 fenêtres) : `user_main` 15,51, mise en file 0,56, copie 37 Kio (gxm83 : 15,71 / 0,57 / 41) ; image 18,35 ms (gxm83 18,81), dans le bruit du trajet. Plus grosses copies 55-68 → 48-59 Kio. Paquet 145 000 entrées, 0 attente, 0 perte, pas de plantage. Le gain vient surtout des passages à étincelles (course automatique : 149 → 59 Kio).
- Part du son sur le cœur 0 (course du joueur gxm85, fenêtres `user_main` ≥ 12 ms) : fil SND 0,78 ms/image, ATRAC 0,14, interruptions 0,88 ; SND_SAS natif déjà sur un autre cœur (1,97 ms). Le séquenceur natif peut donc rendre au plus ~0,8-0,9 ms de cœur 0 sur ~15,5 ms de `user_main`. Lot suivant d'après l'ordre de CLAUDE.md (alléger le cœur 0) : le séquenceur SND.

## gxm86 : entrelacement stéréo du mixeur 0x08A76818, repris de Dominator (2026-11-30 matin)

- `profiles/burnout/host/mix_stereo.cpp` : portage de burnout-legends-d2 (Dominator de7dc82, même code à 0x08AFA3A8), crochets 0x08A7685C (boucle) et 0x08A768B0 (retour). L'hôte fait toutes les passes sauf la dernière (registres VFPU finaux comme avant). `no_native_mix.txt` coupe, `interleave_check.txt` contrôle.
- Contrôle sur la Vita (`ilcheck86`) : 16 384 appels, **0 écart**. Course automatique (`auto86`) : fil SND ~0,74 ms/image (auto83 0,72, auto85 0,79) : gain invisible dans le bruit chez Legends (Dominator : 2,4 → 2,2 ms). Pas de plantage ; les captures de `auto86` n'ont pas été prises (le journal finit normalement).

## gxm87 : les trois boucles natives du mixeur en NEON (2026-11-30 matin)

- Profil Vita de la course du joueur (gxm74profall, fenêtres de course, échantillons groupés par fonction) : son ~6,3 % du cœur 0, dont les trois boucles natives du mixeur ~2,3 % (0x08A75DE4 1,0, 0x08A76B1C 0,9, 0x08A76F98 0,5) ; le reste (~3 %) éparpillé, aucune fonction au-dessus de 0,3 %.
- Les trois boucles (`native_funcs.cpp`) en NEON : 4 voies, mêmes arrondis (multiplication puis addition séparées ; bornage puis troncature ; s16 → flottant exact). Un bloc float → s16 avec NaN ou infini passe par la voie scalaire. `no_mix_neon.txt` : voie scalaire ; `mix_neon_check.txt` : les deux, comparées.
- Contrôle Vita (`neoncheck87`) : addition 77 824 appels, float → s16 53 248 appels, **0 écart**, s16 → flottant 16 384 appels.
- Course automatique `auto87` : fil SND 0,61 ms/image (auto83-86 : 0,72-0,79). Pas de plantage, captures normales.

## gxm88 (mesure) : où le cœur 0 attend le fil des listes (2026-11-30)

- Depuis le paquet, le cœur 0 attend plus le fil des listes (cœur 3) dans la course du joueur : 0,21 ms/image (gxm74profall) → 0,88 (gxm83) → 0,56 (gxm85).
- gxm88 sépare l'attente (avant une liste, moitié de copie, sceGeDrawSync/ListSync, avant un échange d'image) et mesure le travail du fil des listes. Course automatique qui roule (`auto88`, 9 fenêtres, `user_main` 16,2) : attente 1,19 ms/image, dont avant une liste 0,04, synchro 0,00, échange 0,02 : **le reste se fait quand plus aucun fil du jeu ne peut tourner** (ordonnanceur au repos, `ge_front_wait` : le jeu attend la fin d'une liste par son rappel). Fil des listes occupé **6,3 ms/image** (4,0-9,1), presque tout sur les listes.
- Suite : profil PC du fil des listes (`PSPRECOMP_PROFILE_THREAD=ge_front`), pour réduire ce qui reste sur le chemin de la fin de liste.

## gxm89 : priorité du fil des listes 150 → 90 sur le cœur 3 (2026-11-30)

- Sur le cœur 3, le fil des listes avait la priorité la plus basse (150) : derrière la sortie audio (64), SND_SAS natif (70), le mixeur SAS (80), les fils des particules et des marques de pneus (100). gxm89 : 90 (toujours derrière le son). `front_prio.txt` (un nombre) la fixe.
- Courses automatiques qui roulent (même eboot) : priorité 90 (`auto89`, 10 fenêtres) attente du cœur 0 0,87 ms/image, fil des listes occupé 5,3 ms, `user_main` 15,4, image 20,0 ; priorité 150 (`auto89p150`, 8 fenêtres) attente 3,27, fil 10,3, `user_main` 16,7, image 22,3 ; gxm88 (150, `auto88`) attente 1,19, fil 6,4, image 19,8. Les courses automatiques varient beaucoup : tendance favorable à 90, image inchangée dans le bruit. Gardé (pas de régression, pas de plantage). À confirmer dans une course du joueur.
- Incident : une installation lancée avant la réponse de Dominator a fermé sa course en cours (09:11) ; règle notée (attendre un « vas-y » explicite).

## gxm90-92 : architecture de Doro, premiers relevés et quads d'effets en un dessin (2026-11-30)

- Demande de LB : faire l'architecture de Doro. Où en est la chaîne (course du joueur gxm85) : image 18,5 ms ; cœur 0 `user_main` 15,5 ; fil des listes (cœur 3) 6,8 ms/image dont **1,9 ms d'attente du décodeur** ; décodeur GE (cœur 1) occupé ~86 % (~16 ms/image) ; fil GL (cœur 2) 15,8 ms. Les trois cœurs sont près de la limite ; le cœur 0 attend le fil des listes, qui attend le décodeur. Rappel gxm64 : sans aucun dessin, `user_main` reste plein dans les passages chargés (13,9 contre 16,2 ms).
- Liste de course actuelle (PC, `PSPRECOMP_BURNOUT_LIST_REPORT=900`) : ~2 300 mots de commandes ; blocs des particules (143 Kio) et du texte (159 Kio) gardés à 0 octet ; un bloc de 12 Kio encore gardé.
- Décodeur (cœur 1, auto89) : sous-listes fixes 3,0-4,7 ms/image (11 000-19 000 mots), autres mots 7-12 ms/image (3 000-5 000 mots), enregistrements des voitures 3,6-5,4 ms/image (120-190 par image) ; phases : flush ~13 %, voitures ~13 %, décodage des commandes ~14 %, attente ~20-30 %. Fil GL par type : mémoire du jeu ~170 dessins 5,3-5,8 ms, copies de l'image 37-200 dessins 1,4-3,6 ms, maillages natifs 34-68 dessins 0,7-1,3 ms, avec os 60-75 dessins 2,0-2,6 ms.
- gxm90 (lot 1) : les quads d'effets 0x088523E8 en un seul dessin par appel (triangles, couleur dans chaque sommet, sommets 16 octets ; mots de couleur et VTYPE du jeu remis après). Exact seulement si le GE n'éclaire pas ces dessins : compteur `gxm90 effect batches ... lit` dans le décodeur. Courses automatiques gxm90/gxm91 : rendu normal, pas de plantage, mais 0x088523E8 ne tourne que dans certaines courses (4 096 appels dans `fxcheck85`, aucun dans `auto91`) : compteur jamais atteint, éclairage non vérifié. **Coupé par défaut depuis gxm92** (`fx_batch.txt` l'active). Aucun script PC ne déclenche ce système d'effets.
- gxm92 (mesure) : compteur des séries de couleur des particules (`[hand] particles: ... quads a run`). PC Silver Lake : moins de 16 384 séries par course, ~24 dessins « copies de l'image » par image : les particules pèsent peu dans ces scripts.
- Fil GL (course du joueur gxm85) : « appels de dessin et état » 8,0-9,0 ms/image, hachage de la géométrie ~0, ~220-250 dessins sans index par image. Le cache GPU de la géométrie fixe existe déjà (sondes une image sur N) : le coût du fil GL est le nombre de dessins (GXM par dessin, cf. gxm51), pas la relecture des données. gxm92 installé sur la Vita (regroupement des effets coupé).
- Bilan pour la suite de Doro : son architecture enlève le décodeur (cœur 1) et allège le fil GL (moins de dessins), soit au mieux ~1-2 ms d'attente du cœur 0 ; mais gxm64 montre que le cœur 0 reste plein sans aucun dessin dans les passages chargés. Le 60 i/s chargé passe par le code du jeu lui-même (profil plat, 3 161 étiquettes).

## gxm92prof-93 : profil complet du cœur 0, effets à la main accélérés (2026-11-30)

- Version de mesure gxm92prof (`out/vita-prof-z`, 167 unités étiquetées `out/overrides/vita_prof_all`, remises à jour par `patch_native.py` ; crochet de sonde 0x08A03C24 défini, il manquait à l'édition des liens). Course automatique qui roule (`out/remote/prof92`, 9 fenêtres de course, 36 488 échantillons, `user_main` 15,9) ; script `out/remote/scripts/profrank.py` (groupé par entrée de fonction, natifs marqués).
- Premiers postes : **0x088523E8 (quads d'effets à la main) 8,45 %**, **0x08847F24 7,56 %** (= les particules écrites à la main : l'étiquette reste sur le dernier bloc du jeu appelé avant la boucle native), `passe_piste` 2,8 %, 0x08A63190 2,1 %, sous-objets 1,95 %, 0x08848A88 1,3 %… puis un profil plat.
- Cause pour 0x088523E8 : ~716 µs par appel (~170 quads) ; chaque conversion VF2IN passait par `ldexp` et des doubles (~2 700 par appel). gxm93 : facteur constant, arrondi au pair par ajout/retrait de 2^23 en flottant, mêmes bornes. Contrôle Vita (`fxcheck93`) : 2 048 appels, **0 écart** (~190 quads par appel). Le temps par appel reste à mesurer : la course `auto93` n'a appelé aucun effet (ils ne tournent que dans certaines courses).
- Particules à la main : 144 µs par appel, 1,07 quad par série de couleur ; pas de cause évidente (nombre de particules).
- gxm94 : effets — 200 éléments lus par un pointeur hôte, sortie réservée une fois, VMAX en ligne ; particules — particule et réglages lus par pointeurs hôtes (`CopyReader`) quand ce sont des zones de RAM simples. Contrôle PC des particules (Silver Lake, `PARTICLES_CHECK`) : 512 appels, 0 écart sans le paquet (avec le paquet, les écarts sont voulus : un NOP à la place des mots). Contrôle Vita des effets (`fxcheck94`) : 0 écart. Course `auto94` : **particules 144 → 74-90 µs par appel** ; effets 500-518 µs par appel (~190 quads), encore lents, cause non trouvée.
- gxm95 (mesure) : en mode contrôle, `compute()` chronométré contre le code du jeu sur les mêmes appels.
- Coordination de la Vita (demande de LB) : verrou partagé `Z:\Burnout Legends\VITA_LOCK.txt` et file `VITA_QUEUE.txt`, adoptés par les trois sessions.
- gxm95-98 (effets 0x088523E8, contrôle Vita à chaque fois, 0 écart sur 1 024 à 3 072 appels) : chronométrés contre le code du jeu sur les mêmes appels. gxm95 : notre calcul 310 µs, le jeu 220 µs (plus lent que le code traduit !). gxm96 : la seule lecture des 800 temps prend 108 µs. Cause : sur le Cortex-A9 de la Vita, une comparaison flottante suivie d'un branchement fait passer les drapeaux du VFP au cœur et bloque ; la conversion VF2IN en faisait 4-5, 16 fois par quad. gxm97 : conversion par une seule instruction `vcvtr.s32.f32` (au plus proche pair, saturante comme les bornes), NaN testé sur les bits, comparaisons des temps sur les bits (NaN et ±0 traités) : notre calcul = celui du jeu (~350 µs, ~180 quads). gxm98 : préchargement des éléments 3 en avance (un défaut de cache par élément de 144 octets) : lecture des 800 temps 92 → 42 µs ; notre calcul ~350 contre ~365 µs pour le jeu. Le reste (~1,7 µs par quad) n'est pas expliqué.
- Leçon pour tout le code natif de la Vita : éviter les comparaisons flottantes qui branchent dans les boucles chaudes (les faire sur les bits ou avec NEON), et `ldexp`/doubles.
- gxm99-100 (particules, comparaisons C.LT/LE/EQ sur les bits) : A/B dans une même course (`auto100`, alterné toutes les 4 096 appels) : comparaisons VFP **0,900 µs** par particule, sur les bits **1,026 µs** (355 702 / 430 116 particules). Plus lent : annulé (particules = gxm94). Le gain des effets (gxm97) venait donc de `vcvtr` à la place de la conversion en plusieurs comparaisons, pas des comparaisons elles-mêmes ; la leçon notée plus haut se limite aux conversions.
- gxm102 : les particules tournantes (réglages +0xB0 == 5, jusqu'ici laissées au jeu : ~3,3 % du cœur 0 dans `prof92`, étiquettes 0x08848A88…0x08849738) écrites à la main : angle `particule+0x1C × âge × *0x08B6D030`, sinus et cosinus VFPU de `angle × 2/π` quarts de tour, coins `(-s, c)`, `(c, 2s²c)`, `-(c, 2s²c)`, `(s, -c)` × demi-tailles × `*0x08B6D034`. Particularité du jeu reproduite : dans ce chemin, le registre qui reçoit ailleurs le gain (2, 2, 2) garde le vecteur des réglages +0x80 (seul son w reçoit l'alpha) : la couleur est multipliée deux fois par ce vecteur et jamais doublée (trouvé par le contrôle : `C0 B5 9F` = 192 × 0,972² et 192 × 0,911²). Contrôle PC (sans paquet) : Silver Lake et Compact 2 × 4 096 appels, **0 écart**, ~1 500-2 300 appels tournants. Course Vita `auto102` : 5 121 appels tournants, pas de plantage, rendu normal. `no_particles_rot.txt` coupe. Le gain réel se lira dans une course du joueur.
- Course du joueur gxm102 (`user_gxm102`, 18 fenêtres) : image 18,89 ms (médiane 18,80), `user_main` 15,52, mise en file 0,57 ; gxm85 : 18,35 (17,93) / 14,75. Dans l'écart d'un trajet à l'autre (±1 ms) : pas de gain visible à l'image malgré particules ×2 plus rapides, effets réparés et particules tournantes à la main (9 985 appels tournants à la main dans la course, pas de plantage).

## gxm103-104 : les « cycles 60, 50, 45 i/s » vus par LB (2026-11-30 soir)

- Course du joueur gxm103 (`user_gxm103`, 18 fenêtres) : image **17,82 ms (médiane 17,44)**, `user_main` 14,47 (gxm102 : 18,89 / 15,52 ; écart de trajet). Les fenêtres de 300 images vont de ~16,7 à ~21,8 ms (passages calmes et chargés : les cycles 60 → 45 i/s que voit LB) ; chacune a des images de 33-62 ms.
- gxm103 note la place des images de plus de 33,4 ms dans les 300 : ni au rapport (299/0), ni tous les 30 (sondes des modèles) : **en rafales de 2-3 images consécutives de 35-45 ms** (271-273, 243-245, 175-177…), aux moments chargés. Le journal est déjà asynchrone (anneau + fil d'écriture, gxm34) : pas d'accès à la carte depuis le jeu.
- gxm104 (mesure) : les sondes d'à-coups (fil du jeu : envoi des listes, attente du décodeur, fichiers, code du jeu ; décodeur : décodage, enregistrement, attente) passent de 120 à 33,4 ms.

## gxm105-106 : les rafales d'images longues en course venaient des morceaux de piste reconvertis (2026-11-30 soir)

- gxm105 (mesure) : les sondes d'à-coups de gxm104 partaient toutes dans les menus (30 i/s, chaque image dépasse 33,4 ms : 400 lignes épuisées avant la course). Elles ne se déclenchent plus qu'après des images à 60 i/s (une image de moins de 20 ms dans les 8 dernières) ; le fil GL est sondé dès 20 ms dans ce cas. Les quatre arrêts de ~0,6 s par course automatique sont les captures du script (opération `Capture`), pas le jeu.
- Course automatique gxm105 (`out/remote/auto105`, script `out/remote/scripts/hitch.py`) : les rafales de 3 images de 35-60 ms sont des images de **3 000 à 5 700 PRIM** (1 000-2 000 d'habitude), décodage 20-30 ms + enregistrement 15-25 ms sur le cœur 1, que le cœur 0 attend. Par fenêtre, les compteurs de la piste native donnent exactement N morceaux convertis et 2 N vérifiés : **tous les morceaux en vue reçoivent une nouvelle variante dans la même image**, décodés en entier trois images de suite (1 conversion + 2 vérifications).
- Cause (PC, `PSPRECOMP_BURNOUT_VARIANT_WHY=1`, Vita `variant_why.txt` : ce qui a changé depuis l'appel précédent quand un morceau déjà converti demande une variante) : l'empreinte d'un morceau lisait tous les registres GE à son entrée, donc ce qu'avait laissé le morceau ou l'objet dessiné juste avant (TBP0/TBW0/TSIZE, CBP, TPSM, CMODE, BCE, ABE, ATE, échelle UV, adresse des sommets, palette chargée, alpha minimal de la dernière texture, curseur des os). Dès que l'ensemble des morceaux en vue change, chaque morceau suivant voit une autre entrée. Un morceau arrivé à 8 variantes était même décodé en entier à chaque image.
- gxm106 (94bd34a) : `entry_needs` parcourt les mots d'un morceau (le décodeur les exécute tous dans l'ordre, un morceau caché aussi, dessin coupé) et note ce qui est lu avant d'être écrit ; l'empreinte ne lit plus que cela (116 registres au lieu de ~180 pour un morceau à BBOX, plus rien des textures ni des adresses). Les notes de la dernière texture liée sont remises à neutre à l'entrée (aucun dessin ne les lit avant une liaison). La sortie d'une conversion pose tous les registres que les mots écrivent (pas seulement ceux que la conversion a vus changer) et laisse passer ce que les mots ne lisent ni n'écrivent (`TemplateExit::pass` : curseurs, adresses). Vita `no_entry_mask.txt`, PC `PSPRECOMP_BURNOUT_ENTRY_MASK=0` : comme avant.
- Même version : la revérification périodique d'un morceau (reconversion comparée) tombait pour tous les morceaux vus en même temps dans la même image, toutes les 64 images (une image de ~5 000 PRIM, 50-80 ms). Chaque variante part maintenant d'un compte décalé et un morceau de piste est revérifié tous les 256 passages (aucun écart n'a jamais été relevé en course ; filet plus lâche, noté ici). Vita `native_check_old.txt` : comme avant.
- PC (Silver Lake, `out/remote/pc106o` sans le masque, `pc106m` avec) : conversions 0,21 / 0,11 → 0,10 / 0,03 par image, replis 0,19 → 0,06, variantes 50 → 37, **0 écart de vérification**, 4 captures identiques octet pour octet. Compact (`pc106c`) : 0 écart.
- Vita, courses automatiques qui roulent (`auto105`, `auto106` avec `variant_why.txt`), images de course entre le survol de la grille et la première capture du script :

| version | images | images du jeu > 33,4 ms | images du décodeur > 33,4 ms | dont décodées en entier (≥ 2 500 PRIM) |
|---|---|---|---|---|
| gxm105 | 2 729 | 12 | 66 | 20 |
| gxm106 | 1 954 | **0** | **0** | 0 |

  Sur la course entière : morceaux convertis 144 → 78, vérifiés 294 → 132, replis 507 → 177, 0 écart, pas de plantage, captures normales. Image moyenne inchangée (18,0 ms) : le gain est dans les à-coups. Restent hors de cette plage : les 4 premières images de la course (tout est converti, 91 textures envoyées), les captures du script (~0,6 s) et, 1,5-2,5 s après chacune, des images de 35-70 ms dans le code du jeu (le script relit la capture par FTP).
- Reste vu dans gxm105, non traité : pendant le survol de la grille, une image sur trois à 34-39 ms avec ~720 PRIM (le décodeur attend le fil GL, dont le rejeu fait 20-22 ms avec ~8 ms d'attente d'échange).
- À confirmer dans une course du joueur.

## Techniques de Dominator vérifiées chez Legends (2026-11-30 soir)

Dominator est en pause (message de sa session) ; ses deux techniques pour le code du jeu sur le cœur 0, regardées ici avec le profil de la course du joueur (`out/remote/user_profall`, gxm74profall) :

- **Boucles sur la table de 1 224 éléments à bits** (`loops_dom.cpp`) : `match_legends.py` dans l'autre sens (ELF de Dominator → ELF de Legends) ne retrouve aucune des trois fonctions (0x08922BBC, 0x088E688C, 0x0898A6EC : ressemblance 0,10-0,22) ni 0x088E8FF4. Ces boucles n'existent pas dans Legends.
- **Petites fonctions appelées d'une unité à l'autre** (`cross_unit_leaves.py` sur `PSPRecomp/out/gen_opt16`) : la première, 0x08A35244 (2,96 %, ~40 instructions, appelée en boucle par 0x08A27D0C qui tourne en conversion mécanique), est à mesurer avant d'y toucher : avec une étiquette par entrée de fonction, elle reçoit aussi la suite de ses appelants (même effet que 0x08A63190, gxm74profall). 0x08855C50 (2,26 %) est l'étiquette juste avant le natif 0x08855C58. Ensuite : 0x08A7F60C 0,66 % (comparaison de chaînes sans casse, 109 sites d'appel), puis moins de 0,25 % chacune (0x08A39934, 0x0884FBF4, 0x08812DB8, 0x08A3F3AC = l'équivalent de 0x0893CA40 de Dominator, 0x08A7F504…). Hors 0x08A35244, total ~1,5 % des échantillons du cœur 0, soit ~0,25 ms : petit lot possible, pas un levier.
- Rappel des pistes générales déjà fermées pour le code traduit : -O3, table de pages, préfixes VFPU connus, PGO (rien), indices de retour (rien), registres en variables locales (rejeté).
- Dans les passages chargés il manque ~3-4 ms au cœur 0 pour 16,7 ms (`user_main` 16-18 + son ~1 + interruptions ~1). Les deux postes mesurés qui restent : le son encore sur le cœur 0 (fil SND 0,6-0,8 ms + ATRAC 0,1-0,5) et ce que le dessin coûte au jeu par la mémoire partagée (au plus ~2,3 ms, gxm64), c'est-à-dire la suite du paquet de Doro.

## gxm106 dans la course du joueur, gxm107-108 : tampons de géométrie jetés d'un coup, sommets du paquet pris pour de la géométrie fixe (2026-11-30 nuit)

- Course du joueur gxm106 (`out/remote/user_gxm106`, 23 fenêtres, LB : « 44 i/s au pire ») : image 18,3 ms (16,7-19,9). Les rafales de reconversion ont disparu (une seule en ~6 000 images ; morceaux convertis 414 → 129, vérifiés 828 → 237 par rapport à `user_gxm103`). Selon le passage, c'est le cœur 0 (96-97 %), le décodeur (97-98 %) ou le fil GL (97-99 %, jusqu'à 594 dessins par image, 19-20 ms) qui limite.
- Les « freezes » vus par LB pendant `auto106` étaient les 4 captures du script (~0,6 s chacune). `rr3s.sh` accepte `SHOTS=1` (une seule capture, à 22 s).
- Caméra de crash (question de LB : le HUD ?) : la fenêtre du crash (730 sommets éclairés) fait 19,5 ms avec `user_main` 17,6 ms et le cœur 0 à 97 %, le fil GL à 12 ms. C'est le code du jeu, pas le HUD (une dizaine de dessins 2D).
- **À-coup toutes les 60 images** (`hitch GL` : `Present` 11-16 ms, puis `collect` 18-32 ms deux images plus tard, 47 fois dans la course) : `evict_geometry` jetait d'un coup les tampons de géométrie fixe inutilisés depuis 300 images, 600 à 2 400 par balayage. **gxm107** (e1f2eb4) : le balayage retire les morceaux de la table, leurs tampons sont détruits quelques-uns par image (`no_evict_spread.txt` : comme avant). Course automatique `auto107` : 0 image du fil GL avec `collect` ≥ 3 ms (34 dans `auto106`, 47 dans `user_gxm106`). PC : captures identiques.
- **Pourquoi tant de tampons** : dès que la voiture roule, 10 à 24 tampons de géométrie « fixe » neufs par image, 3 000 à 9 000 en attente (jusqu'à 15 Mio), 0,4-1,3 ms par image dans l'allocateur GPU (4,6-6,2 ms dans un crash, `auto107` : fenêtre à 27,9 ms). Trace PC (`PSPRECOMP_BURNOUT_NEW_TRACE`) : ce sont des dessins « en place » dont les sommets ne sont pas dans la mémoire du jeu mais dans la copie d'une liste (sommets des entrées du paquet d'image : marques de pneus, effets ; blocs des listes), à une autre adresse à chaque image. Le fil GL prenait tout dessin en place de 256 octets ou plus pour de la géométrie fixe. Effet de bord du paquet (gxm79, gxm85) et des copies de listes.
- **gxm108** (f8d47ad) : ces dessins portent le type 4 (en place, pas fixe) et passent par le chemin des sommets mobiles (`no_volatile_in_place.txt` : comme avant). PC Silver Lake : 9,8 → 0,1 tampon neuf par image, 3 160 → 197 tampons ; captures identiques (Silver Lake et Compact, 9 captures).
- Vita, courses automatiques sans capture (`auto107`, `auto108`) :

| version | image (ms) | fenêtres | tampons neufs/image | tampons | allocateur GPU (ms/image) | images du jeu > 33,4 ms | images du décodeur > 33,4 ms |
|---|---|---|---|---|---|---|---|
| gxm107 | 18,41 | 15,3-27,9 | 4-24 | 1 400-8 900 | 0,1-6,2 | 139 | 220 |
| gxm108 | **16,98** | 16,2-18,4 | 0,0-0,2 | 80-240 | 0,00-0,01 | **3** | **25** |

  (La course `auto107` a eu un gros crash, 2 200 sommets éclairés, pas `auto108` : une partie de l'écart vient de là.) Pas de plantage, 0 désynchronisation, 0 écart de vérification.
- Objectif donné par LB le 30/11 au soir : viser 70 i/s de moyenne, c'est-à-dire ~14,3 ms par image sur chaque étage (l'écran reste à 60 Hz : c'est de la marge pour tenir 60 partout). Dans `auto108` : `user_main` 13,2-16,3 ms (cœur 0 à 90-96 %), fil GL 12,8-16,9 ms, décodeur 71-89 %.
- gxm108, rendu sur la Vita (`auto108b`, une capture) : piste, voitures, étincelles contre le rail et HUD normaux.

## gxm109 : les quads d'un système de particules en un seul dessin (2026-11-30 nuit)

- Constat (`auto108`) : jusqu'à 68-100 dessins par image au type 0x800102 pour ~4 sommets chacun. Chaque particule a sa couleur, posée par deux mots dans la liste (1,07 quad par série de couleur) : un dessin par particule, sur le décodeur comme sur le fil GL.
- gxm109 (3c84858) : dans le paquet d'image, les sommets des particules à la main portent la couleur de leur série (type 0x80011E, 16 octets, mode direct donc jamais éclairés) ; un système = un dessin. Chaque quad garde la couleur de la série où le code du jeu le rangeait (y compris la première série d'un appel, que le jeu vide avec la couleur 0). Après les quads : les mots de couleur de la dernière série, puis le type de sommet de la liste, remis par le fil des listes (`kRestoreVtype` dans `frame_packet.hpp`, le producteur ne le connaît pas ; une ligne `[packet] gxm109` si ce type n'est pas 0x800102, jamais vue). Vita `no_particles_batch.txt`, PC `PSPRECOMP_BURNOUT_PARTICLES_BATCH=0` : comme avant.
- PC (Silver Lake, `PSPRECOMP_BURNOUT_PARTICLES_HAND=1 PSPRECOMP_BURNOUT_SKID_HAND=1`, `pc109o` sans, `pc109` avec) : 4 captures identiques ; les lots 0x800102 disparaissent (2,2 → 0 par image, peu de particules dans ce script).
- Vita `auto109` : 0 lot 0x800102 (jusqu'à 100 par image dans `auto108`), 5-10 lots 0x80011E en place à la place ; paquet 88 064 entrées, 0 attente, 0 perte ; pas de plantage, 0 écart de vérification. Capture en caméra de crash : fumée et débris normaux. Le gain n'est pas isolé : cette course a eu un ralenti de crash (image 20-23 ms sur deux fenêtres, le fil GL y attend le GPU, échange 7-10 ms par image ; déjà vu avant : 8,1 dans `auto107`, 4,5 dans `auto105`), pas `auto108`. À lire dans une course du joueur.
- Vu au passage, pas une régression : en caméra de crash, deux fines lignes horizontales sombres sur toute la largeur (lignes 127 et 416 de l'image 960×544, soit y = 64 et 208 en pixels PSP). Elles sont déjà dans la capture gxm104 (`auto104/shot3.png`). À regarder.
- Poste suivant repéré sur le décodeur : les enregistrements des voitures, ~4,5-5,1 ms par image (170 par image, ~26 µs chacun, 15 mots d'état chacun puis un `flush` complet).

## gxm110-113 : étincelles (quads d'effets 0x088523E8) — NEON, éclairage, et c'est le GPU qui limite (2026-11-30 nuit)

- Dans une course automatique, la voiture frotte le rail : les quads d'effets tournent presque tout le temps (4 appels par image, 140-200 quads chacun). Sur le cœur 0 : 366-416 µs par appel, soit ~1,5 ms par image.
- gxm110 (1b5f050) : les 16 conversions d'un quad (12 coordonnées, 4 voies de couleur) en 5 conversions NEON. NEON tronque et le jeu arrondit au pair : identique quand la valeur mise à l'échelle est entière, soit |x| ≥ 2^-8 pour une coordonnée, et pour une voie de couleur ≥ 0. Sinon (coordonnée sous 2^-8, couleur négative, NaN) le quad repasse par le chemin scalaire (7 % des quads). `no_fx_neon.txt` : scalaire seul.
- gxm112 : lecture anticipée des éléments plus loin (10 éléments pour la ligne des dates, 4 pour positions et vitesses) : balayage des 800 dates 72-78 → 42 µs par appel.
- Contrôle Vita contre le code du jeu (`fxcheck112`) : **3 072 appels, 0 écart** (174 quads par appel). Calcul 294 µs contre 336 µs pour le code du jeu (avant : ~350 contre ~365) ; course normale : ~296 µs par appel (145-149 quads). Gain réel ~0,3 ms par image de cœur 0 quand les étincelles volent ; le reste est dominé par les défauts de cache sur les éléments (144 octets chacun, froids à chaque appel).
- gxm111 (mesure) : le compteur d'éclairage de gxm90 était sur un chemin que ces dessins ne prennent pas (d'où « jamais atteint »). Compteur posé dans `upload_vertex_state` : **77 824 dessins de type 0x101/0x11D, 0 éclairé**. Le regroupement en un dessin par appel (`fx_batch.txt`, gxm90) est donc exact ; course `auto109fx` avec : rendu des étincelles normal, mais +60 µs par appel sur le cœur 0 (la conversion en triangles). À refaire en écrivant directement des bandes avec la couleur dans les sommets, comme les particules (gxm109).
- gxm113 (mesure) : état des dessins d'étincelles : mélange additif (alpha source, destination fixe à 1), **pas de test alpha**, test de profondeur sans écriture, texture 16×8 indexée, pas de brouillard. Rien à simplifier dans le programme de fragments.
- **Ce qui limite quand les étincelles remplissent l'écran** (`auto112`, fenêtres avec 2 200-2 860 sommets d'étincelles par image) : image 20,6-21,6 ms alors que les cœurs sont à 64-66 % / 53-66 % / 43-47 % et `user_main` à 12 ms. Le fil GL attend l'échange 6-11 ms par image : **c'est le GPU**. Même signature en caméra de crash (fumée), `auto109`. C'est très probablement ce que LB voit en takedown et en crash.
- gxm114 (mesure, `gpu_ab.txt`) : une fenêtre de 300 images sur quatre sans quads d'effets, une sans particules, une sans les deux, pour savoir lesquels chargent le GPU.

## gxm114-115 : étincelles et fumée en un dessin par appel ; la caméra de crash est limitée par le GPU (2026-11-30 nuit)

- gxm114 (mesure, `gpu_ab.txt`) : une fenêtre de 300 images sur quatre sans quads d'effets, une sans particules à la main, une sans les deux. Course `auto114ab` : rien de tranché, le cœur 0 limitait (93-95 %, `user_main` ~15 ms) dans toutes les phases et aucune fenêtre n'était limitée par le GPU. Noté au passage : les lots de type 0x101 qui restent sans les effets sont les marques de pneus (jusqu'à 4 600 sommets par image).
- gxm115 (commit suivant) : `compute()` écrit directement des sommets de 16 octets avec la couleur du quad (type 0x11D) ; les bandes restent des bandes (un PRIM par quad, un seul lot puisque l'état ne change plus). Par défaut puisque ces dessins ne sont jamais éclairés (gxm111). `no_fx_batch.txt` (Vita), `PSPRECOMP_BURNOUT_FX_BATCH=0` (PC) : comme avant. Le mode contrôle (`fx_check.txt`) compare toujours le format étroit au code du jeu.
- Course `auto115` : 4 lots 0x11D par image pour 2 900 sommets (20-45 lots 0x101 avant) ; 392 µs par appel pour 181 quads (comme avant le regroupement, sans les +60 µs de gxm90) ; 0 dessin éclairé sur 49 152 ; capture en ralenti de crash : fumée normale ; pas de plantage, 0 écart de vérification.
- **Caméra de crash** : les deux dernières fenêtres de `auto115` (ralenti de crash, 576-1 125 sommets éclairés, grands nuages de fumée du système d'effets) font **29,4 et 31,4 ms** avec les cœurs à 58-60 % / 41-43 % / 34-35 % : le fil GL attend l'échange 18-20 ms par image, le GPU ne rend qu'une image sur deux. Même signature, moins forte, dans `auto107` (27,9 ms), `auto109` (23,3), `auto112` (21,6). ~725 grands quads de fumée mélangés en additif, à 960×544 : c'est du remplissage. Le regroupement ne change rien à ce coût (il n'est pas établi qu'il l'aggrave ou non : pas de comparaison à scène égale).
- Pistes pour ce cas, à décider par LB (elles touchent à la qualité de l'image) : la résolution dynamique qui existe déjà (`dynres.txt`, coupée), ou la fumée et les étincelles rendues à demi-résolution puis recomposées.
- Autre levier général noté pour LB : l'horloge du processeur est à 444 MHz ; 500 MHz (si son greffon de la Vita le permet) donnerait ~12 % sur les trois étages CPU. Réglage de sa console : pas touché.

## Course du joueur gxm115 (2026-12-01 matin)

Road Rage, Silver Lake, la Super de LB ; `out/remote/user_gxm115/race.log`, 29 fenêtres de course. Nouvel outil `out/remote/scripts/stages.py` : chaque fenêtre par étage (temps CPU du fil = image × charge du cœur), contre la cible de 14,3 ms (70 i/s), et l'étage qui limite.

| | gxm106 (23 fenêtres) | gxm115 (29 fenêtres) |
|---|---|---|
| image, moyenne (pire fenêtre) | 18,40 (19,96) | 18,43 (21,97) |
| cœur 0, ms CPU par image | 16,81 | 16,77 |
| décodeur (cœur 1) | 15,61 | 15,02 |
| fil GL (cœur 2) | 15,35 | **13,45** |
| fenêtres où le fil GL limite / le décodeur / le cœur 0 | 5 / 3 / 10 | 1 / 1 / **21** |
| images du jeu de plus de 33,4 ms (de plus de 45 ms) | 55 (12) | 32 (3) |
| images du décodeur de plus de 33,4 ms | 199 | 93 |

- Le travail de gxm107-115 se voit sur le fil GL (-1,9 ms, il ne limite plus qu'une fenêtre) et sur les à-coups, **pas sur l'image moyenne** : c'est le cœur 0 qui limite presque partout (`user_main` 15-17,6 ms, cœur 0 à 93-97 %). Trajets différents : ±1 ms.
- Au-dessus de 14,3 ms : cœur 0 dans 26 fenêtres sur 29, décodeur 21, fil GL 11.
- Une fenêtre à 21,97 ms est du pur code du jeu (`user_main` 19,7 ms, cœur 0 à 97 %, aucune attente, 172 enregistrements de voitures).
- **Passages limités par le GPU dans la course du joueur** : au moins 134 images où le fil GL attend l'échange 8-15 ms (image 20-26 ms, 24 en moyenne), 240 dessins mélangés par image. La file d'affichage (3 tampons, 2 en attente, sans attente de la synchro verticale dans le rappel) ne bloque que si le GPU a deux images de retard : l'attente d'échange est bien le GPU. Par ricochet le décodeur attend le fil GL, et le jeu attend le décodeur 24-43 ms une image sur trois (« hitch emulation: waited for the worker »). Même cause que la caméra de crash d'`auto115` ; remède à décider par LB (résolution dynamique ou fumée à demi-résolution).
- **Rafales d'envois de textures sur le fil GL** : 52 images notées avec 1 à 16 textures envoyées, 216 envois pour ~700 ms (≈ 1-3 ms l'envoi pour des textures de 64×64 à 256×256), images de 21-34 ms sur le fil GL. À regarder (l'envoi d'une petite texture ne devrait pas coûter 1 ms).
- La sonde `hitch GL` (seuil 20 ms) a épuisé ses 400 lignes sur des suites d'images de 20-21 ms sans aucune attente : ce sont des passages où le fil GL lui-même limite (~590 dessins par image, ~35 µs le dessin). Correction du 1/12 : j'avais d'abord écrit que le fil GL rejouait l'image pendant son enregistrement ; c'est faux, l'image est complète quand il la prend. Seuil passé à 25 ms dans gxm116 pour garder les lignes aux rafales.
- 3 écarts de vérification des morceaux de piste dans une fenêtre, comme dans `user_gxm106` (3 aussi) : antérieur à gxm107-115, à regarder.

## Horloge à 500 MHz par PSVshell, course du joueur (2026-12-01 matin)

- Décision de LB. Son greffon d'horloge (VSH Menu de joel16, `ur0:tai/vsh.suprx`) n'a que quatre profils fixes (0 = 111, 1 = 266, 2 = 333, 3 = 444 MHz ; lu dans le binaire) : pas de 500 MHz, ne jamais écrire 4 dans un `.cfg`. Sa Vita est en 3.60 avec Enso (lu dans les modules du système), version prévue par PSVshell.
- Installé : PSVshell v1.1 officiel (`ur0:tai/PSVshell.skprx`, une ligne sous `*KERNEL` ; ancien `config.txt` gardé en `ur0:tai/config_avant_psvshell.txt` et `out/remote/vita_config_avant_psvshell.txt`). Profil de BRNG00001 réglé par LB : CPU 500, ES4 222, BUS 222, XBR 166. Le VSH Menu reste chargé ; c'est PSVshell qui l'emporte : le journal dit « ARM 500 MHz » dans toutes les fenêtres (la ligne de démarrage dit encore « ARM 444 (requested 444) », lue avant que le profil s'applique).
- Même version gxm115, course du joueur Road Rage Silver Lake (`out/remote/user_gxm115_500`, 26 fenêtres) contre celle du matin à 444 MHz (`user_gxm115`, 29 fenêtres) ; trajets différents (±1 ms) :

| | 444 MHz | 500 MHz |
|---|---|---|
| image, moyenne (pire fenêtre) | 18,43 (21,97) | **17,28** (20,94) |
| `user_main` | 15,47 | 14,23 |
| cœur 0, ms CPU par image | 16,77 | 15,30 |
| décodeur | 15,02 | 13,47 |
| fil GL | 13,45 | 12,45 |
| fenêtres à 60 i/s (≤ 16,75 ms) | 4 sur 29 | 11 sur 26 |
| fenêtres au-dessus de 18,5 ms | 14 | 3 |
| images du jeu de plus de 33,4 ms (hors départ) | 32 | 3 |
| images du décodeur de plus de 33,4 ms | 93 | 24 |

- Gain ~1,15 ms d'image (-6 %), ~8-10 % sur chaque étage CPU (attendu 12 %). Le cœur 0 limite encore les 9 fenêtres qui ne tiennent pas ~60 i/s (96 %) ; il reste au-dessus de 14,3 ms dans 22 fenêtres sur 26.
- 500 MHz demande un greffon noyau chez le joueur : c'est un bonus, le port reste mesuré et jouable à 444.

## gxm116-117 validées, gxm118-119 (mesure) : où passent les 0,6 ms du fil SND (2026-12-01 matin)

- **gxm116-117** (d1e8551, niveaux de mip en NEON) : course automatique `auto117` à 500 MHz, rendu normal, pas de plantage. Chaîne de mip 181 µs par texture (416 µs avec le contrôle `mip_check.txt` dans `auto116` : 262 niveaux, 0 écart). 13 fenêtres : image 17,4 ms, cœur 0 jusqu'à 17,2 ms CPU (97 %, `user_main` 16,1) alors que décodeur et fil GL restent sous 14,3 ms : même à 500 MHz et en course automatique, c'est le cœur 0 qui limite.
- La ligne de diagnostic des écarts de piste (gxm117) a pris 3 écarts dans `auto117` (deux « ops », un « exit misc ») mais ses nombres étaient faux : `%zu` n'existe pas dans le `snprintf` de la Vita. Corrigé dans gxm119 (indice, mots et opération concernée). À relire à la prochaine course.
- **gxm118 (mesure, `snd_probe.txt`)** : le fil SND du jeu (0x08A73C20) découpé à chacun de ses appels système. Course `auto118` (500 MHz, fenêtres de course) : **0,55 ms par image = 0,42 de code du jeu + 0,13 d'appels système** (sortie audio 0,07 pour 1,5 appel, drapeaux de fin SAS 0,02, horloge 0,013). Du code du jeu, **0,36 ms sont le corps de la boucle sous le verrou** (séquenceur des 40 objets, mixage des voix en flux, sortie 2 canaux) : ~0,24 ms par tour, 1,5 tour par image (512 échantillons par tour).
- **gxm119 (mesure PC, `PSPRECOMP_BURNOUT_SND_POINTERS=1`)** : les pointeurs de fonctions que la boucle suit pendant une course : verrou 0x08A6DF08 / 0x08A6DF24, mixage 0x08A76B1C, source des voix 0x08A7ADB4 (2 voix en flux sur 8), rappels de fin de tampon 0x08A670B4 / 0x08A670E8 ; aucun crochet (0x08ED6D30/34, 0x08ED7180, 0x08ED7370 nuls), aucune minuterie, aucune fonction de tick. L'ensemble est fermé : une trentaine de fonctions, toutes dans la bibliothèque de son.
- Le jeu rend le verrou du son ~16 fois par image (`SignalSema` 17,7 par image dont 1,5 du fil SND) : un fil SND natif sur un autre cœur ne ferait presque jamais attendre le cœur 0.
- **Suite décidée : la boucle SND en natif** (voie B du 24/11), d'abord à la place du corps de la boucle sur le fil du jeu (même ordre d'exécution : les sorties audio doivent être identiques à l'octet sur PC), puis sur un fil hôte du cœur 3. À rendre au cœur 0 : au plus ~0,55 ms par image à 500 MHz (~0,6 à 444).

## gxm120-125 : copies de blocs répétées, boucle de jeu découpée, LTO (2026-12-01, toutes les mesures à 444 MHz)

Profil PSVshell de BRNG00001 mis de côté pour ces mesures (`ur0:data/PSVshell/profiles/BRNG00001.500mhz`, copie dans `out/remote/psvshell_profile`) : le journal dit « ARM 444 MHz ». Courses automatiques Road Rage, Silver Lake, Coupé Type 3 (`out/remote/scripts/autov.sh`).

- **Route des menus.** La route de `rr3s.sh` était bonne (vérifiée pression par pression, `out/remote/navdiag/sheet.png`). Les ratés du matin venaient de la sonde de prépasse de gxm121-123, qui reparcourait chaque liste 17 fois et faisait perdre des pressions dans les menus ; ces parcours sont retirés, les pressions espacées de 3,5 s. La route donnée par LB (`ROUTE=lb`) lance une Poursuite avec la Compact de police, qui bute sur la barrière de sens interdit : les mesures du matin dans cette scène (un pas à 1,25 ms) ne valent pas pour une course.
- **Prépasse de mise en file (cœur 0, 0,45-0,55 ms par image)** : parcours des mots ~0,2 ms (~0,3 µs par mot traité ou début de série, même mots en cache : du calcul, pas de la mémoire), copies anticipées des transferts de blocs ~0,24 ms pour 2 transferts de 16 Kio, après le parcours 0,05 ms.
- **gxm121** : tampons des transferts recyclés (plus d'allocation ni de remise à zéro). Gain ~10 % de la copie seulement.
- **gxm123-124 : transferts répétés laissés de côté.** Sur Silver Lake le jeu sauve un coin du tampon d'image vers 0x04170000 puis le restaure, sur chacun des deux tampons d'image. Chez nous l'image est sur le GPU : ces quatre copies ne changent jamais un octet de la VRAM invitée. Suivi dans la prépasse (`ge_render.cpp`, `transfer_repeats` / `transfer_copied`) : deux rectangles de VRAM tenus pour égaux (copiés l'un de l'autre, empreinte du contenu, 64 mots relus à chaque fois), annulés par tout transfert qui écrit dedans autre chose. Course `auto124` : **2 867 transferts laissés de côté, chacun comparé octet par octet à sa destination, 0 écart** ; 944 copiés (685 avec les mêmes octets). Sans sonde (`auto124b`) : copies de transferts 0,00-0,13 ms par image (0,23 avant), captures de la caméra de crash normales. `no_transfer_skip.txt`, `no_transfer_pool.txt` : comme avant. À regarder par LB : deux lignes fines horizontales au quart et aux trois quarts de l'image en caméra de crash (non comparées à une capture d'avant).
- **Boucle de jeu découpée** (versions de mesure `gxm124loop` / `gxm125loop`, `loop_probe.txt` ; repères posés par `patch_loop_marks.py` dans des copies des unités 0002 et 0138, hors de la build normale). Fenêtres chargées, `user_main` 15,5 ms par image :

| Poste (une fois par image à 60 i/s) | ms |
|---|---|
| Rendu du jeu (appel virtuel de 0x0880D210, après l'attente du vblank) | 6,2 |
| Mise à jour du monde 0x08A2F624, par pas : | ~5,6 |
| — 0x08968340 (monde + 240000) | 3,45 |
| — boucle des objets (appel virtuel +0x14) | 0,98 |
| — 0x08A24A80 | 0,73 |
| — reste (0x089F54C0, 0x089F8F54…) | ~0,5 |
| Mise à jour du mode (virtuel +24), par pas | 0,7 |
| 0x0880D09C (0x08A2F9BC, 0x089B2B98), par image | 1,5 |
| Divers | ~1 |

  **Un pas de simulation coûte ~6,3 ms en trafic dense** (3,6 ms pour l'appel du monde dans une scène plus légère à 30 i/s, où il est fait deux fois par image). Le rendu du jeu ~6,2 ms.
- **En mode 60 le jeu ne rattrape pas les images en retard** : 299 images sur 300 font un seul pas dans des fenêtres à 17,5-19,9 ms (`burnout_frame_steps` compte les vblanks du temps émulé, qui n'avance pas plus vite quand l'hôte est lent). Sous 60 i/s le jeu tourne donc au ralenti (5 à 15 %) au lieu de sauter des pas ; s'il rattrapait, une image en retard coûterait ~6 ms de plus.
- **LTO.** Jamais essayée : l'option `PSPRECOMP_LTO` est coupée par défaut. Build à part `out/vita-lto` (LTO sur le code hôte, `-fno-lto` sur les unités traduites recopiées, bibliothèque précompilée telle quelle), version `gxm124lto`. Course `auto124lto` contre `auto124b`, à nombre de dessins égal (455-484 par image) : décodeur 23-26 µs par dessin contre 25-28, fil GL 27 contre 29 µs, soit **~5-7 % (≈ 0,7 ms chacun)** ; cœur 0 inchangé. Pas de plantage ; rendu non contrôlé par capture. Une seule paire de courses : à confirmer avant d'en faire la build par défaut.
- Reste de la matinée (500 MHz, avant le passage à 444) : sonde du fil SND (0,55 ms par image dont 0,36 dans le corps de la boucle, ensemble de fonctions fermé), voir la section précédente.

## Carte du cœur 0 en Road Rage chargé (2026-12-01, 444 MHz, versions de mesure gxm126loop à gxm130loop)

Repères de `patch_loop_marks.py` descendus niveau par niveau (`out/remote/scripts/loopbuild.sh VERSION UNITÉ:PLAGE…` construit la version de mesure et remet la build normale ; `loopsegs.py` moyenne les fenêtres chargées). Les repères coûtent ~0,5-1 ms par image : les valeurs sont un peu gonflées, les proportions tiennent. `user_main` ~15,5 ms par image, un pas par image :

| Poste | Fonction | ms par image |
|---|---|---|
| **Simulation (par pas)** | | **~6,3** |
| Voitures complètes : joueur et 3 rivaux, 4 appels | 0x08975620 (depuis 0x08968340) | ~3,3 |
| — répartis sur ~8 sous-fonctions (0x08982724 ×2 par voiture, 0x0897DDF4, 0x08976B8C…) | | 0,2-0,9 chacune |
| Boucle des objets du monde (4 appels) | virtuel → 0x08A06EB8 | 1,0 |
| Sous-système 0x08A24A80 | | 0,7 |
| Mise à jour du mode | virtuel → 0x0881444C | 0,7 |
| Trafic simple, paires, reste de 0x08968340 | | ~0,6 |
| **Rendu du jeu (par image)** | 0x08814574 | **~6,2** |
| Rendu 3D | `rendu_image` 0x08A36D78 | ~4,4 |
| — passe des véhicules | 0x089F5CE0 | 1,6 |
| — passe 0x08A30FB4 | | 0,9 |
| — passe 0x08A27D0C | | 0,4 |
| — `passe_piste` (native) | 0x08A352E8 | 0,36 |
| — autres passes | | ~0,8 |
| 2D / HUD | 0x0886B5DC | 0,6-0,8 |
| **Fin d'image** | 0x0880D09C (0x08A2F9BC, 0x089B2B98) | 1,5 |
| Divers | | ~1 |

- Le profil « plat » du cœur 0 se lit donc ainsi : la moitié est la simulation, dont plus de la moitié dans la physique de quatre voitures (0,8 ms par voiture et par pas), sans fonction dominante à l'intérieur.
- `passe_piste` n'est plus qu'à 0,36 ms (0,85 le 29/11, ~5 ms le 15/11) : le travail natif sur la piste a porté. La passe des véhicules (1,6 ms) est maintenant la première du rendu.
- Pistes qui en sortent, par gain possible : la physique des voitures (3,3 ms, code traduit pur calcul flottant : candidate à une réécriture à la main fonction par fonction, avec contrôle contre le code du jeu), la passe des véhicules 0x089F5CE0 (1,6 ms), la boucle des objets 0x08A06EB8 (1,0 ms), la passe 0x08A30FB4 (0,9 ms).

- Niveau suivant de la physique des voitures (gxm131loop, 444 MHz) : dans 0x08974394 (0,24 ms par voiture), presque tout est un seul appel, **0x08A3C868** (2 676 octets, moteur : parcours d'un arbre avec pile locale, sans autre appel que 0x08A3B7E8 ; une requête par voiture et par pas, ~0,18 ms l'appel, 0,6-0,7 ms par image). Dans 0x08976B8C, l'appel 0x08973F24 (1 136 octets) fait 0,38 ms par image pour 6,5 appels. 0x08A3C868 est le premier candidat à une réécriture à la main : fonction fermée, résultat comparable octet par octet à celui du code du jeu.

## gxm132-139 : collisions des voitures à la main (2026-12-01, 444 MHz)

`profiles/burnout/host/collide_native.cpp`, unité 0142 recopiée et patchée (`patch_native.py` : saut 0x08A3C88C, saut 0x08A3EEF8, points de contrôle 0x08A3D2C4 et 0x08A3EFB4). Interrupteurs : `no_collide_hand.txt` coupe, `collide_check.txt` compare au code du jeu (PC : `PSPRECOMP_BURNOUT_COLLIDE_HAND` 0 / 2).

- **Requête sphère contre l'arbre de collision 0x08A3C868** (une par voiture complète et par pas). Reprise après son appel de 0x08A3B7E8 (laissé au jeu) : parcours de l'arbre avec pile (demi-nœuds, masque), feuilles de triangles (sommets u16 × 1000 / 65536 + base s8 × 500, fiches d'indices, quatrième indice = second triangle), test sphère-triangle, filtre de surface, entrées de 64 octets dans la liste de l'objet (+496). Même arithmétique que le code du jeu dans son ordre ; les quatrièmes composantes que le jeu écrit sans les avoir posées sont lues dans les registres VFPU au crochet. ~27 nœuds, ~7 feuilles, ~70 triangles et ~8 entrées par appel.
- **Découpage d'un triangle par la boîte de la voiture 0x08A3EEF8** (trois passes du découpeur 0x08A3EC60 ; appelé par 0x08973F24, ~19 fois par requête, presque toujours sans intersection). Les quatrièmes composantes des sommets interpolés viennent de la pile non initialisée du découpeur, lue de la même façon.
- **Contrôle contre le code du jeu : 0 écart.** PC : 3 072 requêtes et 57 344 découpages, entrées comparées bit pour bit ; course en natif : 5 captures identiques à celles du code du jeu, mêmes compteurs. Vita (courses automatiques Road Rage Silver Lake, `auto132chk` à `auto139chk`) : 8 192 à 9 216 requêtes et ~160 000 découpages par course, 0 écart, 0 cas laissé au jeu, dans chacune des versions (scalaire, NEON, ordre changé).
- **Gain sur la Vita, par appel** : requête 120-140 µs (code du jeu, caches chauds) → ~70-85 µs à froid (55-70 à chaud) ; découpage ~6 → ~3 µs (dont ~1-2 µs d'horloge dans les deux). Soit de l'ordre de **0,2 ms par image pour la requête et 0,1-0,2 ms pour le découpage**, estimés d'après les temps par appel et 3,3 requêtes par image ; pas mesuré sur l'image entière (deux courses automatiques ne se comparent pas à ±0,5 ms).
- **Ce n'est pas le gain attendu, et la raison compte pour la suite.** Sur PC la version à la main fait 2-3 µs contre ~137 pour le code traduit. Sur la Vita elle ne gagne que ~1,7×. Mesure par parties (gxm135, caches chauds, par appel) : parcours de l'arbre 8 µs, décodage des sommets 10 µs, tests sphère-triangle ~65 µs. La seconde passe à chaud ne gagne que ~15 % : ce n'est pas la mémoire. Les tests coûtent ~0,6-0,9 µs par triangle, soit ~5-6 cycles par opération flottante.
  - gxm134, tout en NEON (sommets, produits scalaires par trois, produit vectoriel) : exact, même temps que le scalaire.
  - gxm136, décision sur les six produits scalaires avant la normale (racine et division seulement pour les triangles gardés ; même résultat, un contact est les deux) : 83 → 55-63 µs à chaud. 64 × (racine + division) = 5,8 µs.
  - gxm137, comparaisons en masques NEON regroupés dans un mot : exact, **plus lent** (90 µs contre 55), annulé.
  - gxm138, scalaire et NEON chronométrés dans la même course : NEON ~5 % sous le scalaire ; NEON gardé.
- **Conclusion pour la physique des voitures (3,3 ms)** : c'est du calcul flottant, et le Cortex-A9 de la Vita le fait lentement quel que soit le code. Réécrire à la main une fonction de pur calcul rend ~40 % de son temps, pas 90 %. Les ~2,4 ms restants de la physique ne rendraient donc au mieux que ~1 ms, fonction par fonction. Ce qui rapporte, c'est ce qui supprime du travail (ici : ne pas calculer la normale des triangles écartés), pas la traduction en natif.
- `sceKernelGetProcessTimeWide` coûte ~1 µs l'appel : les chronos des natifs appelés des dizaines de fois par image sont échantillonnés (1 appel sur 16 ou 64).
- Piège du jour : `autov.sh` cherche le journal du nom de la version ; un eboot gardé sous un autre nom que sa chaîne de version rate ses trois essais sans le dire.

## gxm140 : deux lignes fines horizontales dans les menus et en caméra de crash (2026-12-01)
- Signalées par LB avec gxm124, en fait plus anciennes (présentes dans `auto115/shot1.png`) : une ligne sombre aux rangées Vita 126-127 et 416, soit les rangées PSP 64 et 208.
- Cause : les deux bandes du HUD et des menus sont des sprites 512×64 (0,0-512,64 et 0,208-512,272) qui couvrent leur texture bord à bord, en filtrage linéaire avec bouclage. En double résolution, la dernière rangée du sprite mélange la dernière rangée de la texture avec la première. Reproduit sur PC avec `--scale 2` (rien en résolution simple) ; dessins trouvés par `PSPRECOMP_BURNOUT_TARGET_TRACE`.
- Correction (`ge_gl.cpp`, `batch_uv_inside`) : un dessin 2D d'au plus 16 sommets dont les coordonnées de texture restent dans la texture est échantillonné sans bouclage. `no_clamp_2d.txt` (Vita) ou `PSPRECOMP_BURNOUT_NO_CLAMP_2D` (PC) remet l'ancien comportement.
- PC `--scale 2`, 10 captures des menus : seules changent les rangées 63 et 208 (lignes parties), les rangées 0 et 271 et la colonne du bord (même mélange, sur les autres bords des bandes). PC en résolution simple : 3 captures sur 5 identiques, 5-6 pixels d'un niveau sur le bord d'un sprite du HUD dans les deux autres.
- Vita `auto140` (caméra de crash) : plus de ligne. À confirmer par LB dans les menus.

## Libérer le cœur 0 : le fil SND du jeu sur un autre cœur (2026-12-01 soir, étude)
- Demande de LB : libérer le cœur 0. Le natif est largement fait et le flottant à la main ne rend que ~40 % (gxm132-139) : la voie restante est de déplacer du travail vers les cœurs libres (cœur 3 à ~40 %).
- **Le runtime du code traduit n'accepte qu'un fil hôte** : `Runtime::chain_depth_`, `dispatches_since_import_` et la frontière de famine (`run_starvation_boundary`, qui change de fil du jeu) sont des membres modifiés à chaque appel chaîné, dans des fonctions en ligne compilées dans toutes les unités. Faire tourner du code traduit sur un second fil hôte demande donc soit de reconstruire toute la bibliothèque, soit **une copie à part des unités concernées, compilée contre un runtime de remplacement** (mêmes méthodes : `invoke_chained_call`, `invoke_chained_direct`, `memory`, `unsupported`, `arithmetic_overflow`). La même infrastructure servirait à une physique en parallèle.
- **Code du fil SND (0x08A73C20), mesuré sur PC** (`PSPRECOMP_BURNOUT_SND_CLOSURE=1`, toutes les étiquettes des unités 0152-0157, 0165, 0166 marquées par `patch_loop_marks.py`, course Compact) : 288 étiquettes dans les unités 0152, 0154, 0155, 0156, 0157, 0165, 0166 ; 9 appels indirects, tous vers ces unités (0x08A670B4, 0x08A670E8, 0x08A7ADB4, 0x08A76B1C, 0x08A75D98, 0x08A6DF08, 0x08A6DF24, 0x08A77D70) ; aucune cible ailleurs ; 49 étiquettes partagées avec les autres fils (fonctions de la bibliothèque de son appelées des deux côtés), aucune avec les interruptions. Imports du fil (gxm118) : sortie audio bloquante 13F592BC, GetThreadId 293B45B8, SignalSema 3F53E640, WaitSema 4E3A1105, horloge 3F7AD767, trois appels SAS (68A46B95, A0CF2FA4, CB2E439E).
- Plan : copies `snd_unit_NNNN` de ces 7 unités contre un `SndRuntime` (dispatch privé par adresse, piège sur toute adresse hors de l'ensemble), fil hôte sur le cœur 3, les 8 imports servis sans passer par l'ordonnanceur, le sémaphore du son relié à un verrou hôte des deux côtés. Gain visé : ~0,55-0,6 ms de cœur 0 plus les changements de fil. Validation par l'oreille (LB) et `sas_dump.txt`.

## gxm141-143 : le fil SND du jeu sur un fil hôte du cœur 3 (2026-12-01 soir, pas encore validé sur la Vita)
- Fait comme prévu : `snd_runtime.hpp` (`SndRuntime`), `tools/make_snd_units.py` (copies des 7 unités, pièges sur les 8 autres unités nommées), option CMake `BURNOUT_SND_UNITS_DIR`, `snd_host` dans `burnout_hle.cpp` (9 imports servis hors de l'ordonnanceur, sémaphore du son relié à un verrou hôte : le côté émulation le tient tant que le compteur du sémaphore vaut 0). Vita : actif sauf `no_snd_thread.txt` ; PC : `PSPRECOMP_BURNOUT_SND_THREAD=1 PSPRECOMP_BURNOUT_NATIVE_SND_SAS=1` avec `--sound-dump DIR` (sans son activé, le fil reste dans l'émulation).
- PC (`pc_sndthread`, `pc_sndthread2`, `pc_sndthread3`) : course au bout, captures identiques à la référence. Le côté jeu prend le verrou 8 252 fois en 3 700 images (~2,2 par image), jamais plus de 0,8 ms. Le PC ne dit rien du son (temps émulé plus rapide que le réel).
- **gxm141 a figé la Vita** (18:05, course `auto141`) : le jeu a démarré (journal écrit), puis plus de réponse du port 1338 ni du FTP, ping seul ; redémarrage à la main nécessaire. **Cause, lue dans le code** : le verrou de l'état SAS (`snd_native::SoundMutex`) tourne à vide sans jamais dormir (`host_sleep_ms(0.0)` ne fait rien). Jusqu'ici ses deux preneurs étaient sur deux cœurs (émulation, SND_SAS). Le fil déplacé (priorité 72) le prend aussi (`__sceSasGetEndFlag`, `__sceSasSetKeyOff`) et il est sur le même cœur que SND_SAS (priorité 70) : dès que SND_SAS se réveille pendant que l'autre tient le verrou, il tourne pour toujours et l'autre ne reprend jamais la main. Le cœur du système est alors pris à 100 % en priorité 70 : FTP et vitacompanion affamés. Sur PC, sans affinité, ça ne peut pas arriver.
- gxm143 : le verrou SAS dort 50 µs après 20 000 tours ; le verrou du sémaphore du son est à part (`HoldLock`, 2 000 tours puis sommeils de 0,25 ms), car le côté jeu peut le tenir pendant qu'il attend un fil du cœur 3. Compteurs dans le journal (`[snd] SND thread: … holds`, toutes les 4 096 prises et à la fin). **Jamais lancée sur la Vita** : à essayer avec LB à côté (un gel demande sa main). `eboot_gxm143.bin` gardée ; gxm141 et gxm142 supprimées.
- À part : la version de mesure `gxm140loop` (fin d'image) n'a pas démarré le jeu en trois essais (17:40-17:57). Cause : `loopbuild.sh` cherchait un numéro de version écrit en dur (gxm139) pour poser le sien ; l'eboot portait donc une autre chaîne et `autov.sh` attendait un journal qui n'existait pas. Le script lit maintenant la version de l'arbre et s'arrête s'il ne peut pas poser la sienne. `eboot_gxm143loop.bin` reconstruite (à lancer avec `loop_probe.txt` et `no_snd_thread.txt`).
- Piège : un verrou tournant n'est sûr que si ses preneurs ne partagent jamais un cœur, et que si son repli est un vrai sommeil.

## gxm143 sur la Vita : échec, le fil SND déplacé est coupé par défaut (2026-12-01, 22 h)
- Premier lancement de gxm143 avec LB (fil sur le cœur 2, `snd_thread_core2.txt`) : son saccadé, illisible, puis jeu bloqué ; LB a dû redémarrer la console une deuxième fois.
- Journal (`out/remote/gxm143_crash.log`) : `SND thread on the host: outside unit at 08A725C8 (00000099)` dès le film d'introduction. Le fil appelle du code de l'unité 0153, qui n'est pas dans les copies : la liste des 7 unités venait d'une course PC où le son est muet, donc d'un parcours incomplet. Le fil s'arrête là (plus de son séquencé), et il s'arrêtait en tenant le verrou du son : le côté jeu attendait pour toujours.
- Erreurs de méthode : une fermeture de code mesurée sur PC en mode muet ne vaut pas pour la Vita ; un fil qui échoue doit rendre son verrou ; un essai risqué ne part pas sans l'accord de LB, même s'il est à côté.
- État laissé : le déplacement est **coupé par défaut** (`snd_thread.txt` pour l'essayer, plus `no_snd_thread.txt`), le fil rend son verrou en cas d'échec, eboots gxm141-143 supprimés, **gxm140 installée**.
- **Décision de LB (1/12, 22 h) : on ne touche pas au cœur 3** (cœur du système). Ne plus y ajouter de fil. Les fils déjà dessus (sortie audio, fil des listes, SND_SAS, décodeur de musique) restent tant que LB ne demande pas de les sortir.
- Pour reprendre un jour : mesurer la fermeture sur la Vita elle-même (ou copier toutes les unités nommées, 15 au lieu de 7), valider d'abord le son par l'enregistreur `snd_dump`, et seulement avec l'accord de LB.

## gxm144 : LTO validée en course, fin d'image découpée (2026-12-01 soir, 444 MHz)
- **gxm144 = gxm140 compilée avec LTO sur le code hôte** (`out/vita-lto`, le code traduit reste en `-fno-lto`). Courses du joueur à 444 MHz (`user_gxm140.log`, `user_gxm144.log`), médianes par fenêtre, passage figé de 15 fenêtres retiré de gxm140 : image 18,2 → 17,8 ms, cœur 0 16,7 → 16,3, décodeur 16,1 → 14,0, fil GL 14,4 → 13,1 ; images de plus de 33 ms 89 → 2 (courses de longueurs différentes). Le décodeur ne limite plus ; le cœur 0 limite 13 fenêtres sur 23, jusqu'à 19,4 ms (590 dessins). Aucun défaut d'image vu par LB. **Versions livrées en LTO désormais.**
- Mesure `loop144` (gxm144loop, course automatique, 8 fenêtres, `user_main` 15,9 ms) : la fin d'image 0x0880D09C se résume à deux appels : **0x08A69894 0,72 ms** (dans 0x089B2B98 ; appelle 0x08A65C04-0x08A66EDC) et **0x08999BBC 0,67 ms** (dans 0x08A2F9BC ; appelle des fonctions de la zone du lecteur de musique 0x089AF1AC-0x089B2CBC et 0x08A6DE90/0x08A6DECC, près du verrou du son 0x08A6DF08). Probablement de la tenue du son et de la musique sur le cœur 0, à confirmer au niveau suivant. Le reste de la boucle : mise à jour du monde 0x08A2F624 4,9 ms, appel indirect 0x0880D058 1,7 ms, appel indirect vers 0x0880D230 5,7 ms (rendu).
- Note : le jeu n'est pas sur RenderWare (FONCTIONS.md, 15/11) ; le « pilote RenderWare » dont parle Doro correspond chez nous à `dessin_objet`, `dessin_sous_objet`, `passe_piste`, `pose_texture`.

## Chantier « suite de Doro », étape 1 : qui écrit encore les mots que le cœur 1 décode (2026-12-02 nuit, PC)
- Relevé PC (`out/pc_attrib144/log.txt`, course Compact, `PSPRECOMP_WATCH_WRITE=0x08400000 _SIZE=0x200000 _AGG=1 PSPRECOMP_BURNOUT_ATTRIB=1100` ; ATTRIB compte en images GL, 1 854 sur 3 700 vblanks : 2400 ne déclenche rien). 754 images : **3 268 mots, 365 PRIM, 2 752 sommets par image** encore décodés.
- Écrivains (adresse de retour de l'appel qui écrit) : aucune ne dépasse 10 %.
  - Deuxième famille d'appels de listes (0x08A35618 / 0x08A35A8C / 0x08A35C50 / 0x08A36048, sous 0x088545F8 → 0x08858680 → 0x088575B8, non identifiée le 15/11) : ra 08A35C34 10,4 %, 08A36048 5,5 %, 08A35A8C 4,9 %, 08A35618 2,2 %, 08A35EDC, 08A360E4, 08A356B8 : **~25 % des mots, aucun PRIM** (états et CALL vers des listes de modèles).
  - Passe 0x08A3628C et voisines : ra 08A366E0 7,1 % des mots mais **18 % des PRIM** (67 par image), 08A3638C 6 %, 08A364C8 3 % des PRIM.
  - Famille 0x0884Axxx (ra 0884AB88, 0884AAAC, 0884AA80) : ~21 % des PRIM.
  - 08844720 / 088446C0 (autour de `dessin_sous_objet`) : 21 % des sommets.
  - Listes fixes des modèles (régions 0x09600000, 0x09700000, 0x08400000, 0x08500000) : ~14 % des mots, ~25 % des PRIM.
- Suite : identifier la deuxième famille et la passe 0x08A3628C (lecture Ghidra), puis passer la première au paquet d'image, avec contrôle par captures PC.
- Lecture Ghidra (`out/ghidra/family2.c`) : la « deuxième famille » 0x08A35618 / 0x08A35A8C / 0x08A35C50 / 0x08A36048 n'est pas une famille à part : ce sont des morceaux de `passe_piste` (0x08A352E8, déjà native) que Ghidra découpe en fonctions. Ses ~25 % de mots sont les BASE + CALL des tronçons de piste (+0xCB4, +0xD24, +0xDF4 ; morceaux déjà dessinés en GXM direct depuis gxm74) : beaucoup de mots, peu de travail par mot.
- **0x08A3628C** : passe d'objets posés avec transparence (instances de 0xA0 octets par case, état 0xE7 / 0x22 / 0xDB avant chaque matériau, VTYPE 0x116, CALL +0x8C), jamais passée en natif ; ses PRIM (ra 08A366E0) viennent de la découpe 0x088596DC des instances coupées par le bord de l'écran.
- **Constat pour la suite** : depuis le LTO, le décodeur (cœur 1) ne limite plus. L'étape 1 seule le soulage mais ne rend au cœur 0 que ce que lui coûte l'écriture des mots (au plus ~2,3 ms, gxm64). Le gain du cœur 0 vient de l'étape 2 (rendu du jeu en parallèle), dont la faisabilité dépend de ce que le rendu lit et écrit dans l'état du jeu : à mesurer d'abord.
- **Étape 2, premier relevé : ce que le rendu écrit dans la mémoire du jeu** (PC, course Compact, 2 700 vblanks, `PSPRECOMP_WATCH_WRITE=0x08800000 _SIZE=0x1800000 _AGG=1`, nouveau tableau `[watch-region]` par fonction d'entrée et zone de 64 Kio dans `src/guest_memory.cpp`, `out/pc_regions/log.txt`). 80,8 millions d'écritures, pile (0x09FA0000) exclue de ce qui suit.
  - Le rendu (entrée 0x08A36B9C / 0x08A370E8 et fonctions de dessin) écrit surtout des tampons à lui : ~4 Mio d'écritures par zone dans 0x09C80000-0x09D7FFFF (ra 0x08851CD0 : 13,4 millions, des sommets fabriqués à chaque image), à garder privés au fil de rendu.
  - Mais il écrit aussi dans des zones que la simulation écrit : 0x08EB0000 (2,25 M), 0x08BE0000 (0,73 M), 0x08DD0000 (0,50 M), 0x08BF0000, 0x08DF0000, 0x08B60000. Ce sont elles qui décident de la faisabilité : soit des caches propres au rendu (alors privés), soit de l'état relu par la simulation (alors à rejouer sur le cœur 0, règle de Doro).
  - Suite : pour chacune de ces six zones, les écritures du rendu par adresse de retour et les lectures de la simulation (il faut une trace des lectures, que le runtime n'a pas encore).

## gxm145 : LTO sur tout le programme, code traduit compris (2026-12-02 nuit, 444 MHz)
- Bibliothèque du code traduit compilée avec `-flto -ffat-lto-objects` en plus des options habituelles (`out/vita-ltogen`, 149 Mo ; unités 0045/0051 reprises de l'ancienne bibliothèque, `libburnout_generated_spliced.a`), eboot `out/vita-ltoall` (LTO hôte + code traduit, mêmes unités recopiées que gxm144). Édition des liens ~1 h. Eboot 12,9 Mo (13,2 pour gxm144). `out/remote/eboot_gxm145.bin`.
- Course automatique (`out/remote/auto145`, 444 MHz, 9 000 vblanks, 9 fenêtres) : pas de plantage, son normal (6 400 sous-alimentations, 6 400-8 448 pour les versions 132-140). Médianes contre `auto140` : **cœur 0 15,3 → 13,3 ms**, décodeur 12,9 → 9,0, fil GL 12,3 → 11,6. Fenêtres à scène voisine (2-4) : cœur 0 11,0 / 13,2 / 15,9 → 10,5 / 12,7 / 14,6. Les courses automatiques 132-140 donnaient 15,3-17,1 ms de cœur 0. À confirmer par une course du joueur (les courses automatiques ne valent pas pour un gain).
- gxm144 remise sur la Vita après la course.

## Étape 2, faisabilité : ce que la simulation et le rendu se partagent (2026-12-02 nuit, PC)
- Sonde `render_split_probe.cpp` (PC Windows seulement, `PSPRECOMP_BURNOUT_RENDER_SPLIT=PREMIÈRE_IMAGE_GL,IMAGES`) : protection des pages de la RAM invitée (4 Kio, `VirtualProtect`) ; à l'entrée de `rendu_image` 0x08A36D78 toute la RAM est fermée (lectures et écritures du rendu relevées), jusqu'à son bloc de retour 0x08A374CC (nouveau crochet `burnout_hook_08A374CC`, posé à la main dans `out/overrides/pc/generated_unit_0140.cpp` et ajouté à `patch_native.py`) ; pendant la simulation suivante, les pages écrites par le rendu sont fermées et celles qu'il lit seulement sont en lecture seule. La pile autour du sp d'entrée est exclue ; les pages touchées d'abord par un autre fil (GL) sont écartées.
- Course Compact, 300 images à partir de l'image GL 1100 (`out/pc_split2/log.txt` ; mêmes chiffres avec et sans `--async-ge`). Par image : le rendu lit seulement **~200 pages** et en écrit **~72** (~290 Kio). La simulation suivante touche **~25 des pages écrites par le rendu** (lit 25, écrit 12) et **écrit ~24 pages que le rendu lit**. ~173 pages écartées (fil GL), surtout des modèles et textures fixes (0x09500000-0x097FFFFF : 105 pages).
- Pages écrites par le rendu et touchées par la simulation : 0x08B60000, 0x08BA-0x08BF, 0x08C40000, 0x08C60000, 0x08D50000, 0x08D60000, 0x08DC0000, 0x08DF0000, 0x08E30000, 0x08EB-0x08ED, 0x09060000 (1 à 5 pages chacune). Fonctions de la simulation qui y touchent en premier : 0x08A2F854 et 0x08A2F7B0 (dans la mise à jour du monde 0x08A2F624), 0x08A09F48, 0x089A4000, 0x0880F20C / 0x0880F2D4, 0x08968A98 ; le `pc` de dispatch reste imprécis (« 08A370E8 » est un point de retour, pas la fonction fautive).
- **Lecture** : à la page près (le partage réel est plus petit : deux objets voisins sur la même page comptent), ce que les deux phases se partagent tient en ~50 pages par image (~200 Kio). Une copie de ce que la simulation change avant que le rendu le lise coûterait de l'ordre de 0,05-0,1 ms. **Le volume de données ne bloque pas l'étape 2.** Ce qui la bloque est ailleurs : le runtime traduit n'accepte qu'un fil hôte (le rendu du jeu est du code traduit, ~6 ms), et toute version à deux fils attend le oui de LB.
- Suite proposée : affiner au mot près sur ces ~50 pages (sonde d'écriture ciblée sur ces zones), puis décider avec LB s'il veut lancer le chantier du runtime à deux fils (copie du runtime pour le fil de rendu, comme `snd_runtime.hpp`, qui a échoué pour le son).
- **Course du joueur gxm145 (2/12 matin, 444 MHz, `user_gxm145.log`, 24 fenêtres) contre gxm144 du même matin (`user_gxm144_new.log`, 21 fenêtres)** : image médiane 18,1 contre 17,8 ms, cœur 0 16,4 contre 15,8, décodeur 14,2 contre 13,7, fil GL 13,0 contre 12,7 ; le cœur 0 limite 18 fenêtres sur 24 (13 sur 21). Le trajet de gxm145 a plus de dessins (jusqu'à 590 par image). **Aucun gain mesurable : le gain de la course automatique ne tient pas.** gxm145 reste stable (aucun plantage, son normal), mais le LTO du code traduit n'apporte rien dans la course du joueur.

## Étape 2 : relevé de ce que le rendu exécute et appelle (2026-12-02 matin, PC, accord de LB pour essayer)
LB (2/12, 7 h) : « essaye au pire l'étape 3 [le rendu sur le cœur 1]. si ça plante on reste avec la 144 ». Sonde `render_split_probe.cpp` étendue (PC) :
- **Code exécuté** (`PSPRECOMP_BURNOUT_RENDER_CODE=1100,300` : `.text` rendu non exécutable pendant `rendu_image`, carte du linker `/MAP`, `out/remote/scripts/codepages.py`, `out/pc_rcode`) : **51 unités traduites sur 170** (0001-0021, 0087-0090, 0104-0166 en partie), plus nos natifs voitures, particules, marques, effets.
- **Appels système** (`PSPRECOMP_BURNOUT_RENDER_IMPORTS=1`, observateur `set_runtime_import_observer` ajouté à `src/runtime.cpp`, `out/pc_rimp`) : le fil du rendu ne fait par image que 2 `sceKernelGetSystemTimeLow`, 6 paires `WaitSema`/`SignalSema` sur le sémaphore 0x1010 (verrou du gestionnaire de listes GE 0x08BF9B80, partagé avec le rappel de vblank « fil -2 »), 2 `sceDisplayWaitVblankCB`, 1 `sceGeDrawSync`. Pendant ses attentes, le rappel de vblank met en file la liste de l'image précédente (`sceGeListEnQueue` 0x08400000 / 0x084FFFE0, double tampon) et change l'image affichée ; le fil SND et l'ATRAC tournent.
- **Tous ces appels tombent dans le prologue** de `rendu_image` (jusqu'au retour de 0x088574F0, adresse 0x08A370E8). **La partie 0x08A370E8 → retour 0x08A374CC ne fait aucun appel système et ne cède jamais la main** (577 rendus, 0 appel, ni du fil du rendu ni d'un autre fil). Sur PC elle prend 0,70 ms des 1,42 ms de `rendu_image` (attentes comprises).
- Partage mémoire de cette seule partie pure avec la simulation suivante (`PSPRECOMP_BURNOUT_RENDER_SPLIT_PURE=1`, `out/pc_split_pure`) : elle écrit ~60 pages par image, la simulation en touche ~21 ; la simulation écrit ~24 pages que la partie pure lit.
- Boucle principale (`out/ghidra/mainloop.c`, `out/ghidra/rendu_image.c`) : le « rendu du jeu » (6,2 ms sur la Vita) est un appel virtuel qui contient `rendu_image` (~4,4 ms) puis d'autres dessins (HUD 0x0886B5DC). Ceux-ci écrivent dans le même gestionnaire de listes 0x08BF9B80 : un fil de rendu doit les prendre aussi, sinon deux fils écrivent les listes en même temps.
- Plan qui en découle : le cœur 0 garde le prologue (synchro verticale, échange des listes, attente du GE) ; le fil de rendu (cœur 1 ou 2) prend la partie pure et la suite de l'appel virtuel, avec sa propre pile invitée et ses copies des 51 unités (méthode `snd_runtime.hpp`) ; `loop_call` des natifs passe par le runtime du fil courant ; l'image suivante attend la fin du rendu précédent à l'entrée de `rendu_image`. Reste à régler avant un essai Vita : l'état que la simulation suivante modifie pendant que le rendu le lit (~24 pages, objets à identifier), et les variables globales de nos natifs partagées entre simulation et rendu.
- **Point d'arrêt du découpage (2/12 matin)** : dans la course du joueur gxm144 du matin, les passages chargés donnent cœur 0 16-19 ms, décodeur (cœur 1) 14-17 ms, fil GL (cœur 2) 13-16 ms. Les ~4 ms de la partie pure du rendu, posées sur le cœur 1 ou 2, le porteraient à 18-21 ms : il deviendrait le goulot. **L'étape 2 seule ne rapporte rien tant que le décodeur et le fil GL n'ont pas été allégés** : c'est l'ordre de Doro (étape 1 d'abord). Le travail du jour reste utile pour plus tard : point de coupure 0x08A370E8 sans appel système, reprise du cœur 0 à 0x0880D230 (après l'appel virtuel du rendu, seuls s0 et ra y sont relus), crochet « saut » `JUMPS_RT` pour faire les deux, `loop_call` (natives) comme seul point d'entrée vers le code du jeu à rediriger, méthode `snd_runtime.hpp` pour les 51 unités. Le HUD (bandes 2D 0x08A60B38, chaîne 0x08814C50 → 0x08878AD8) prend aussi le verrou des listes une fois par image, hors de `rendu_image`.
- **Voitures sur le décodeur, ventilation (2/12 matin, `auto144cd`, gxm144 + `car_detail.txt`, chronos compris)** : fenêtres chargées 150-170 enregistrements et 90-120 dessins par image, **~5,1 ms par image** : rejeu des ~15 mots d'état 0,8-0,95 ; avant le flush 0,4-0,6 ; flush 2,9-3,0 (texture 0,86-0,96, autres états 0,71-0,78, état des sommets et os 0,48-0,52, matrices 0,31-0,34, enregistrement du dessin 0,30-0,34, cible 0,15). Aucun poste ne domine : le gain passe par un chemin des voitures qui ne repasse plus par le rejeu des mots ni par le flush général (état GXM préparé une fois par modèle et matériau, seuls matrices et os changent), soit l'étape 1 de Doro pour les voitures. Estimation : la moitié environ, ~2-2,5 ms de cœur 1 dans les passages chargés.
- Correction (LB, 2/12) : le « chemin des voitures avec état préparé une fois par modèle » que je proposais a déjà été essayé et annulé deux fois (gxm6/6b et gxm58/61, plus lents sur la Vita). Pas repris. Le mode `car_detail.txt` gonfle lui-même la mesure de ~5-8 µs par enregistrement : coût réel des voitures ~27 µs par enregistrement, ~4,2 ms par image dans les passages chargés (course du joueur gxm144).
- **gxm146 = gxm144 sans les compteurs de performance** (`BURNOUT_PERF_COUNTERS=OFF`, `out/vita-lto-nopc`, arguments `out/remote/vita_lto_nopc_args.txt`), demandée par LB pour mesurer ce que coûtent les chronos du journal. Le journal ne donne alors plus le temps par cœur : comparer aux fps affichés.
- gxm146, précisions : sans `PERF_COUNTERS` la build devient la version joueurs (nom « 0.0.3 », journal `ux0:data/burnout-0.0.3.log`, pas d'interrupteurs de test ni de course scriptée, **résolution dynamique active**). Pour une comparaison juste avec gxm144, nouvel interrupteur `no_dynres.txt` (lu seulement dans cette build) qui garde 960×544 fixe ; posé sur la Vita. Contrôle (`check146.sh`) : démarre, « dynamic resolution off ». **gxm146 installée** pour la course de LB du soir.

- **Sans chronos (2/12 soir).** La 1re course de 0.0.3 tournait à 30 i/s : `fps60.txt` n'était lu que dans les builds avec compteurs (les builds joueurs tournaient donc à 30 en course). Corrigé (463a9df), version gxm147 (`out/vita-lto-nopc`, `no_dynres.txt`). Course de LB à 444 MHz (`user_gxm147.log`, fenêtres de course à partir de l'image 1500) : image médiane **17,3 ms**, moyenne 17,6, 9 fenêtres sur 27 à 60 i/s, max 20,6. gxm144 le matin (`user_gxm144_new`) : médiane 17,7, moyenne 17,9, 5 sur 20, max 21,3. Les compteurs coûteraient ~0,3-0,4 ms par image, mais c'est dans la marge du trajet (±1 ms).

## gxm148-149 : 60 i/s d'office, appels directs vers les petites fonctions (2026-12-02 soir)

- **gxm148** (99b4ef8) : 60 i/s en course par défaut dans toutes les builds, décision de LB ; `fps30.txt` remet 30. Builds joueurs : `out/vita-lto-nopc`.
- **gxm149** : technique ic1-ic2 de Dominator. 11 petites fonctions appelées d'une unité à l'autre (`cross_unit_leaves.py` sur `user_profall`) ont une copie hôte de leur corps traduit, inchangé (`host/inline/`, `make_inline_copy.py`). `tools/inline_leaves.py` remplace 70 sites d'appel dans 32 unités (les 15 déjà patchées et 17 copiées telles quelles de `gen_opt16`, dans `out/overrides/vita-inl`, unités ≥ 0,3 % du profil ; 0045 et 0051 exclues). Fonctions refusées parce qu'elles sautent hors d'elles-mêmes : 0x08A7F60C, 0x08A7E398, 0x08A6C130. Build `out/vita-lto-inl` (args `out/remote/vita_lto_inl_args.txt`). Pas de contrôle PC : les copies viennent du corpus Vita.
- Course de LB, 444 MHz, fenêtres à partir de l'image 1500 (`user_gxm149.log`) : médiane **16,9 ms**, moyenne 17,2, 11 fenêtres sur 23 à 60 i/s, max 18,7. gxm147 : 17,3 / 17,6, 9 sur 27, max 20,6. gxm144 : 17,7 / 17,9, 5 sur 20, max 21,3. Aucun plantage. L'écart reste dans la marge d'un trajet à l'autre (±1 ms) ; le gain attendu est ~0,1-0,3 ms.

## gxm150prof-151 : profil de la course du joueur, enveloppe des textures en natif (2026-12-02 soir)

- **gxm150prof** (`out/vita-prof-z`, unités étiquetées `out/overrides/vita_prof_inl` = `vita_prof_all` + `patch_native.py` + `inline_leaves.py` sur les 284 sites ; 0045 et 0051 hors liste). Course de LB (`out/remote/user_prof150`), fenêtres de course 18-36 (`profrank.py ... 18`) : code du jeu 76 %. Premiers postes : `dessin_sous_objet` 8,2 %, `passe_piste` 6,5 %, 0x08A63190 5,8 %, `dessin_objet` 4,8 %, 0x08847F24 4,7 % (particules), bandes 2D 1,8 % ; `sceGeListEnQueue` 10 % (0,6-0,7 ms/image mesurées dans le gestionnaire vblank 0x08A37B94). Étages : cœur 0 16,7 ms en moyenne, décodeur 14,8, fil GL 13,2.
- 0x08A63190 est le retour de l'enveloppe 0x08A63180 (sp - 32, ra gardé, a1 = 0, 0x08A63984). Ses appelants natifs (effets 0x08852844 puis quads 0x088523E8, marques de pneus 0x0884AB9C) passaient par le runtime ; leur travail natif suivant était compté sur cette étiquette.
- **gxm151** (9e7146d) : `loop_call` fait 0x08A63180 à la main (`burnout_tex_wrapper`) et appelle 0x08A63984 directement (`burnout_tex_direct`). Coupé avec `no_native_tex.txt` ou en mode contrôle. Course de LB (`user_gxm151.log`, avec un passage par le menu pause) : médiane 17,2 ms, moyenne 17,4, 9 fenêtres sur 27 à 60 i/s, max 20,2 ; pas de plantage. gxm149 : 16,9 / 17,2. Dans la marge d'un trajet à l'autre.
- **gxm152** (f7c6de1) : correctif du klaxon de la circulation (`patch_horn.py`, issue #3, jusqu'ici seulement sur PC) appliqué à l'unité 0103 des overrides Vita.
- **gxm153** (f4a415b) : boucle des quads de 0x0884FEE0 à la main (`burnout_jump_0885022C` → 0x08850764 ; lueurs face à la caméra, un PRIM par quad). Contrôle PC (`PSPRECOMP_BURNOUT_GLOW_CHECK=1`, `PSPRECOMP_BURNOUT_NATIVE_FX=0`) : Silver Lake 512 appels, 4 649 quads, 0 écart ; Compact 1 024 appels, 0 écart ; captures identiques avec/sans. Vita `no_hand_glow.txt` coupe. Course de LB (`user_gxm153.log`, 444 MHz) : médiane **16,8 ms**, moyenne 17,3, **15 fenêtres sur 26 à 60 i/s** (gxm151 : 9 sur 27, gxm149 : 11 sur 23), max 22,2 ; pas de plantage. LB : « je pense qu'on y est ».
- Incident : à 20:46 un `vita_turn.sh` arrêté par TaskStop à 17:10 (installation de gxm147) a pris son tour et réinstallé gxm147 ; tué, gxm153 réinstallée.
- **gxm154** (599622c) : 0x0884DFFC à la main (objets qui tournent : position + vitesse x dt + gravité 0x08B6DDC0 x dt², y gardé au-dessus de +12 ; rotation 0x0884DE30 portée, frac(tours + tours x dt) x 360° ; matrice par 0x08855BA0 / 0x08855C58 via `loop_call`). Sur la Vita, VSIN/VCOS comme le corpus `gen_opt16` (`vfpu_sin`, en double) ; sur PC comme le corpus PC plus ancien (`std::sin` en float) : sans ça, 5 écarts d'un bit sur 4 096 appels venaient de cette seule différence de corpus. Contrôle PC (`PSPRECOMP_BURNOUT_SPIN_CHECK=1`, toute la RAM + registres sauvés) : Silver Lake 1 024 appels, Compact 4 096 appels / 1 785 objets, 0 écart. Vita `no_hand_spin.txt` coupe.
- **gxm155** (e92ae7b) : 0x0884FBF4 à la main (emplacements libres d'effets : +12 = 0, un appel par image ; étiquette 0x0884FC20 ~0,5 %). PC : 4 captures identiques avec/sans. Vita `no_hand_clear.txt` coupe. Bourrage de la build avec compteurs : 0x2684 (gxm154c ; le segment finissait à 0x740 puis pile à 0x000, `vita-elf-create` plantait).
- Course automatique gxm154c (compteurs, `out/remote/auto154c`) : pas de plantage, course jusqu'au bout. gxm155 installée (démarrage vérifié), à jouer par LB.

## gxm155 en course, gxm156 : musique qui ne passe plus au morceau suivant (2026-12-03 matin)
- **Course de LB gxm155** (`out/remote/user_gxm155.log`, 444 MHz, 39 fenêtres) : médiane 16,7 ms, moyenne 17,1, 25 fenêtres sur 39 à 60 i/s, pire 18,9 ms. Aucun plantage. (gxm153 : 16,8 / 18,1 / 16 sur 29 / 29,8.)
- **Musique en boucle** (signalée par LB, issue GitHub #4) : le correctif du 15/11 (`GetStreamDataInfo` / `AddStreamData` demandent les octets du .mus au rythme de la lecture, longueur des MP3 lue dans l'en-tête Xing/VBRI ou le débit) était resté non commité dans `PSPRecomp` (branche laps-0.0.4) et n'avait jamais été repris pour la Vita. Reporté tel quel (`burnout_hle.cpp`, `music.cpp`, `music.hpp`) dans **gxm156** (build joueurs, `out/remote/eboot_gxm156.bin`). Bourrage de la build joueurs 0x2134 → 0x2D34 (le segment finissait à 0x424). Pas encore testé par LB (prévu avec un test de plusieurs circuits).
- **Physique des voitures : pas la piste espérée.** Dans le profil de la course de LB (`user_prof150`), le code traduit de 0x0896-0x0898 ne pèse que 1,7 % du cœur 0 (221 fonctions, aucune au-dessus de 0,17 %). Les 3,3 ms de la carte du 1/12 étaient gonflées par les repères et comprenaient les collisions, natives depuis. Tout le code traduit restant (~36 % du cœur 0) est éparpillé sur ~2 650 étiquettes, les plus grosses à 0,3-0,4 %, dont ~6 % dans la bibliothèque du son (0x08A6-0x08A7, interdite). Le portage fonction par fonction n'a plus de gros poste à prendre.

## gxm157 : plus de freeze quand on passe un morceau (2026-12-03 soir)
- Course de LB gxm156 (`out/remote/user_gxm156b.log`, 444 MHz) : gros freezes du cœur 0 à chaque changement de MP3 (303 ms, **1 770 ms**, 457 ms), LB passait les morceaux à la main. Cause : `music::close` attendait que le fil de la musique finisse de charger tout le MP3 précédent en mémoire (10-22 Mo, 1-2 s de lecture de la carte). Déjà vu avant (444 ms dans gxm151), rare tant qu'on ne passe pas les morceaux.
- **gxm157** : `close` n'attend plus un morceau MP3 sur lequel le fil travaille ; il le marque `closing` et le fil le libère (`free_closed`). Le chargement se fait par blocs de 256 Kio et s'arrête au bloc suivant si le morceau est fermé. Build joueurs `out/vita-lto-inl`, `out/remote/eboot_gxm157.bin`. Démarrage vérifié sur la Vita ; à tester par LB en passant plusieurs morceaux en course.
- **Course de LB gxm157** (3 courses, `out/remote/user_gxm157.log`, 444 MHz) : 28 changements de MP3 (dont ~20 passés à la main d'affilée), pire attente au changement **144 ms** (1 770 ms avec gxm156). Les morceaux passent aussi seuls au suivant (issue #4 réglée). Fenêtres de course : médiane 16,7 ms, moyenne 17,0, 158 sur 178 à 60 i/s. Reste vu : ~1,1 s à l'ouverture d'une vidéo de menu (FEMain.pmf, WTour.pmf), menus seulement.

## gxm158 : choix du nombre de tours en Course simple (2026-12-05)
- Signalé par LB : la ligne TOURS (1 à 9) de SELECT OPTIONS en Course simple, faite le 14/11 sur la branche `laps-0.0.4` de `PSPRecomp` (f0ee4db, 0e2464f, e37e22a ; validée sur la Vita en 0.0.4-tours1), n'avait jamais été reprise dans `perf-textures`. Même oubli que le klaxon (gxm152) et la musique (gxm156).
- Report par cherry-pick des trois commits, sans conflit (`bonus_menu.cpp/.hpp`, `bonus.cpp/.hpp` : un octet de tours après les 100 octets de `unlocks.bin`, les anciens fichiers se lisent toujours ; `main_vita.cpp`, `main_pc.cpp` ; `tools/patch_race_laps.py`).
- Côté code traduit, rien à générer : le corpus Vita `gen_opt16` contient déjà les appels dans les unités 0045 et 0051 (c'est pour ça qu'elles étaient « reprises de l'ancienne bibliothèque » depuis le 24/11 : l'hôte ne fournissait pas les fonctions). Comparées à `gen_opt15`, elles ne diffèrent que par ces lignes. Recopiées dans `out/overrides/vita-inl` et ajoutées à la liste des overrides de `out/vita-lto-inl` (`out/remote/vita_lto_inl_args.txt` mis à jour ; 0103, déjà dans le cache depuis gxm152, ajoutée aussi au fichier).
- Build joueurs `out/vita-lto-inl` : `vita-elf-create` plantait (segment de code fini à 0x71C dans sa page) ; bourrage 0x2D34 → 0x3718 (fin à 0x0FC). `out/remote/eboot_gxm158.bin`, installée le 5/12, démarrage vérifié (`check158.sh` : 60 i/s en course, 21 musiques, paquet d'image sans perte). À tester par LB : Course simple, ligne TOURS, course à 2 ou 5 tours, choix retrouvé après relance, World Tour inchangé.

## gxm159 : choix du circuit en Course simple (2026-12-07)
- Signalé par LB après gxm158 : en Course simple, on peut tout changer, mais la course part toujours sur un circuit au hasard.
- Cause : la ligne TOURS rangeait sa plage {1, 9, mot} à menu + 240, juste après celle de RIVAUX (menu + 232). Ces 8 octets appartiennent au jeu : après le choix d'une région, CIRCUIT restait grisé sur RANDOM. Reproduit sur PC (`burnout_headless --bonus-menu`, unités 0045/0051 ajoutées aux overrides de `out/pc-z`) : USA choisi, CIRCUIT grisé, course sur B2/C6_V2. Même essai en laissant menu + 240 intact : CIRCUIT actif.
- Correctif : la plage est copiée dans notre zone (`kArena + 0x3000`, libre). PC : USA + Silver Lake FWD → `Tracks/US/C3_V1` ; USA + Interstate FWD + 4 tours → `Tracks/B2/C5_V1` (comme sans la ligne TOURS), « LAP 1/4 » en course.
- Build joueurs `out/vita-lto-inl` (pas de changement de bourrage), `out/remote/eboot_gxm159.bin`, installée le 7/12, démarrage vérifié (`check159.sh` : 60 i/s, 21 musiques, paquet sans perte). À tester par LB : choix de région et de circuit, nombre de tours.
- **gxm160** (même jour) : LB signale ensuite la voiture forcée en Compact et « 1 tour » qui donne 4 tours. Même cause : sur l'écran de la voiture, le menu des options reste en mémoire avec le curseur sur TOURS, et la ligne captait encore GAUCHE/DROITE (la catégorie ne changeait pas, chaque appui ajoutait un tour). Le jeu ne gère pas lui-même une 4e ligne (essayé sur PC : l'indice reste figé), son code ne connaît que 3 lignes. Correctif : la ligne ne réagit et ne réécrit son texte que si l'écran affiché (0x08D77BE0) est le menu des options ; le total des tours reste réécrit à chaque image jusqu'à la course, car le jeu remet 3 après les options (sans ça, LAP 1/3). PC : MUSCLE puis retour à Compact Type 2, 1 tour → « LAP 1/1 ». `out/remote/eboot_gxm160.bin`, installée le 7/12, démarrage vérifié (`check160.sh`).
- **Validée par LB sur la Vita le 7/12** : circuit, voiture et nombre de tours bons en Course simple.

## gxm161 : résolution dynamique coupée par défaut (2026-12-07)
- Décision de LB : la build joueurs reste en 960×544 fixe, comme toutes ses validations depuis le 2/12 (sa Vita avait `no_dynres.txt`, désormais sans effet). `ux0:data/burnout/dynres.txt` la remet. `out/remote/eboot_gxm161.bin`, installée le 7/12, démarrage vérifié (`check161.sh` : 60 i/s, 21 musiques, paquet sans perte, plus de ligne dynres dans le journal). LB fait ce soir un test d'installation comme un joueur.

## Version 1.0.0 et VPK joueurs (2026-12-07)
- Build joueurs : numéro 1.0.0 (journal `ux0:data/burnout-1.0.0.log`), décision de LB ; même code que gxm161. `out/remote/eboot_gxm162.bin`. README.fr.md / README.md mis à jour (60 fps, moteur GXM maison, tours, musiques perso, version US, problèmes connus actuels).
- La cible VPK de CMake emballe encore `eboot_gl.bin` (vitaGL) : le VPK 1.0.0 est fait à la main, `out/vpks/BurnoutLegends-Vita-1.0.0.vpk` = contenu du VPK tex135 (LiveArea, bonus, cartes postales, signatures, polices, icônes de sauvegarde, vidéo du titre) + eboot 1.0.0 + `param.sfo` refait par `vita-mksfoex` (celui de tex135 avait une clé parasite « ;APP_VER 01.00;-s;TITLE_ID=BRNB00001 ») + `shd/` : les 392 shaders compilés de la carte de LB (`ux0:data/burnout/shd`, copie dans `out/remote/shd_card`). L'appli installée n'en avait que 62 (ceux du 24/11) : sans `libshacccg`, un joueur aurait manqué ceux ajoutés depuis.
- Pas encore installé : LB fait le test d'installation comme un joueur le soir du 7/12.
