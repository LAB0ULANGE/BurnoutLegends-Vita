# Burnout Legends Vita — rapport du chantier 60 i/s (12 → 26 novembre 2026)

Source de tous les chiffres : `PERF_LOG.md` (chaque mesure y est détaillée,
avec ses journaux). Ce rapport en est le résumé.

## 1. Le point de départ (12 novembre)

Mesure en Road Rage (US C1), 960×544, version 0.0.82 :

| Cœur | Rôle | Temps par image |
|---|---|---|
| 0 | code du jeu recompilé | ~32 ms |
| 1 | traduction des listes GE du PSP en dessins | ~28 ms |
| 2 | dessin (vitaGL) + attente GPU | ~20 + 10 ms |
| 3 | son (SAS) | ~3,5 ms |

Image ~37 ms (~27 i/s). Pour 60 i/s il faut **16,7 ms sur chaque cœur** :
les trois premiers étaient à 2× le budget. Le 480×272 ne gagnait que 2 ms :
le problème était le processeur, pas le GPU.

Découverte clé du 13 novembre : le même code du jeu, **sans affichage**,
tourne en **9,2 ms** par image. Avec une charge mémoire artificielle sur les
autres cœurs : 15,3 ms. Le code du jeu est ralenti surtout par le **trafic
mémoire des autres cœurs** (la Vita n'a qu'un bus mémoire partagé).

## 2. Ce qui a été fait, dans l'ordre

### 2.1 Code généré (traducteur MIPS → C), fin octobre – 13 novembre
- Gardé : -O3, mémoire du jeu par table de pages, vue mémoire privée,
  préfixes VFPU connus à la compilation, divisions 64 bits natives
  (−1 ms au banc). Banc : 87,6 → ~9 ms.
- Rejeté : registres du jeu en variables locales (+31 % plus lent),
  préchargements.

### 2.2 Cœurs 1 et 2 sous vitaGL (13 – 15 novembre)
- Gardé : copie des listes partagée, hachage de la géométrie avec
  préchargement (−5 ms cœur 2), cache d'état GXM dans vitaGL, palettes en
  cache (−1 ms), triangles plats indexés, chronométrage 1 dessin sur 16.
- Rejeté : décor vérifié 1 image sur 4 (feux qui clignotent, vu par toi),
  front GE sur le cœur 0, raccourcis de textures.

### 2.3 Rendu natif (CLAUDE.md, 15 – 23 novembre)
Idée : ne plus traduire les listes GE, mais produire les dessins directement
depuis le code du jeu.
- **Piste** (`passe_piste`) : sections jouées en natif, tex31 : ~33 → ~26 ms
  (~38 i/s). Puis tex108/109 : sections refusées à tort corrigées (cœur 1
  85 → 63 %).
- **Objets posés, effets, marques de pneus, particules** : natifs
  (tex122-128).
- **Voitures** : enregistrements natifs, os calculés en natif et skinning
  par le GPU (tex124-142).
- Sous vitaGL, l'image restait vers 23-26 ms : le fil GL (cœur 2) bornait,
  donc beaucoup de gains du cœur 0 ne se voyaient pas.

### 2.4 Moteur de rendu GXM maison, sans vitaGL (23 – 24 novembre)
- `gxm_gl.cpp` remplace vitaGL. Même scène : fil GL 30 → 11-16 ms.
- Ta course Silver Lake (gxm1) : ~45 i/s ; petits gels = shaders compilés
  en pleine course → shaders livrés dans l'app (gxm2).
- **Depuis gxm1, c'est le cœur 0 (code du jeu) qui limite.**

### 2.5 Décharger le cœur 0 (24 – 25 novembre)
- gxm4 : la mise en file des listes n'attend plus le cœur 3 (attente
  1,1-1,7 → 0,02 ms) ; musique décodée plus en avance (gels MP3 réglés).
- gxm5 : son SND_SAS natif sur le cœur 3, mélangeur natif actif, records de
  voitures sans copie, manette lue une fois : **image 23,5 → 22,3 ms**.
- Rejeté : sommets en mémoire vidéo (gxm4), rejeu des matériaux de voitures
  (gxm6 : voitures transparentes, plus lent), regroupement des os de
  voitures (gxm7 : pas de gain), PGO (rien de mesurable).

### 2.6 GPU et cœur 0, nuit du 25 au 26 novembre (gxm8 → gxm11)

| Changement | Effet Vita |
|---|---|
| découpes (feuillage) dessinées après les opaques | GPU −0,5 ms |
| FXAA : coordonnées calculées par sommet | GPU −1,3 ms |
| objets posés découpés par le GPU | **cœur 0 −1,8 à −2,6 ms** |
| couleurs en demi-précision dans les shaders | GPU −2 ms |
| FXAA en demi-précision | GPU −0,4 ms |

Courses automatiques : **Silver Lake 21,5 → 16,7 ms (60 i/s)**, Aéroport 60.

### 2.7 Ta vraie course du 26 au matin (gxm11, Silver Lake)
Image 21,0 ms (~48 i/s), `user_main` 17,4 ms (gxm7 : 22,5 / 19,0).
Le cœur 0 est à 96 %.

### 2.8 Journée du 26 novembre
- gxm12 : copie des listes partagée avec le cœur 3 → plus lent, annulé
  (même résultat qu'au 13 et au 19 novembre).
- Mesure de la gêne entre cœurs (courses auto) : sans enregistrement des
  dessins, le jeu gagne ~1,7 ms ; sans dessin GL, ~0,5 ms.
- Son SND natif et dessin direct des voitures : jugés en plusieurs jours
  pour ≤ 1-2 ms chacun, pas lancés.
- gxm13 : « indices de retour » dans le code généré (PC identique au bit
  près) → aucun gain sur la Vita, annulé.

## 3. Pourquoi on a l'impression de tourner en rond

1. **Les courses de test ne ressemblent pas à tes courses.** Même circuit,
   même version :

   | | course auto (✕ tenu) | ta course |
   |---|---|---|
   | voitures dessinées / image | 66-76 | 130-148 |
   | code du jeu (`user_main`) | 10,5 ms | 17,4 ms |
   | image | 16,6 ms (déjà 60) | 21 ms |

   Les derniers essais ont été jugés sur une scène qui tourne déjà à 60 :
   ils ne pouvaient rien montrer.
2. **Beaucoup de mesures datent de vitaGL**, quand le cœur 2 limitait
   l'image et sur Compact (6-18 voitures). Un « pas de gain » d'alors ne
   prouve rien aujourd'hui.
3. Les 7 ms d'écart entre course auto et vraie course ne sont pas
   expliquées : jeu qui calcule plus (voitures proches, IA, collisions) ou
   gêne mémoire plus forte ? Tant qu'on ne le sait pas, on choisit les
   pistes à l'aveugle.

## 4. Ce qui a été jugé sous vitaGL et jamais remesuré sous GXM

| Élément | État | À refaire ? |
|---|---|---|
| conclusion « alléger le cœur 1 ne sert plus » (tex111) | tirée sous vitaGL, Compact | **oui** : c'est le test gxm14 |
| mélangeur audio natif | actif depuis gxm5 | non |
| découpe native, vue native (`native_clip`, `native_worldview`) | coupées : plus lentes sur le cœur 0 lui-même | non (ne dépend pas du rendu) |
| sondage de géométrie sur le cœur 3 | coupé (trafic mémoire) | non |
| tampons d'effets en 1x | −1 ms, baisse de qualité | ton choix |

## 5. Où on en est (soir du 26 novembre)

- Vita : gxm11 (meilleure version), `fps60.txt` et `walk_timing.txt`.
- Prêt à installer : **gxm14** = gxm11 + l'interrupteur de mesure
  `half_skip_ab.txt` : toutes les ~10 s, 10 s pendant lesquelles le cœur 1
  n'enregistre qu'une image sur deux (affichage à 30 i/s, jeu à sa vitesse).
- **Ton test** : Road Rage, Silver Lake, voiture Super, 2-3 minutes.
  L'écart du code du jeu entre les deux types de périodes dira si les 7 ms
  viennent de la gêne mémoire (on attaque le cœur 1 : voitures,
  enregistrement) ou du calcul du jeu (le rendu n'y peut plus rien ; on
  regarde ce que le jeu fait en plus avec beaucoup de voitures).

## 6. À ne pas oublier avant une version publique
- Régénérer le dossier `shd` livré (tous les shaders ont changé depuis gxm10).
- Liste des tests « 30 i/s stable » à refaire sur GXM.
