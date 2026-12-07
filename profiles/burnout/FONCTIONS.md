# Carte des fonctions du jeu

Les fonctions de Burnout Legends (ULES00125) que nous avons comprises, et
celles réécrites à la main en C (`host/native_funcs.cpp`, branchées par
`tools/patch_native.py`).

- **Coût** : part du temps du code du jeu dans la mesure Vita du
  2026-11-12 (Road Rage, Waterfront, `burnout-mesure-profile.txt`,
  `tools/profile_report.py`).
- **États** : comprise, réécrite, vérifiée PC (mode `PSPRECOMP_BURNOUT_NATIVE_CHECK` :
  aucune différence sur une course), testée Vita (en jeu, gain mesuré).

| Adresse | Nom | Ce qu'elle fait | Coût | État |
|---|---|---|---|---|
| 0x08A3C868 | `collision_sphere_decor` | Hitbox sphère d'une voiture (centre, rayon) contre les triangles du décor. Boîte de la sphère contre la zone de l'arbre du circuit (min/max), puis pour chaque triangle : 3 coins lus (n° sur 1 octet, positions en entiers 16 bits × échelle + décalage), normale (produit vectoriel, normalisée), distance sphère-triangle. Commence par appeler 0x08A3B7E8. | 4,5 % | comprise |
| 0x08A3FCD4 | `boite_visible` | Une boîte (8 coins) est-elle dans le champ de vision ? 0 dehors, 1 en partie, 2 dedans. | 1,2 % (2026-11-08) | réécrite (2026-11-09, commit 5e3964b), vérifiée PC |

## À identifier (les plus coûteuses de la mesure)

| Adresse | Coût | Notes |
|---|---|---|
| 0x088486D8 | 3,8 % | |
| 0x0897FD60 | 3,7 % | |
| 0x0884AB9C | 2,9 % | |
| 0x08A3D2DC | 2,7 % | voisine de `collision_sphere_decor` |
| 0x08A99388 | 2,0 % | |
| 0x08A998FC | 2,0 % | |
| 0x08A3EC60 | 1,8 % | |
| 0x08978F18 | 1,7 % | |
| 0x0898076C | 1,5 % | |

`collision_voiture_voiture` (rivaux et circulation, takedowns) : pas encore trouvée.

## Rendu (étape 1 du rendu natif, 2026-11-15)

Trouvé sur PC (`PSPRECOMP_WATCH_WRITE=0x08400000`, `_SIZE=0x200000`,
`_AGG=1` : chaque commande CALL écrite dans les listes de l'image est
comptée avec sa chaîne d'appels, retrouvée en parcourant la pile ;
`perf_logs/research_callchain_compact_pc.txt`). Le jeu n'est pas sur
RenderWare (aucun nom Rp/Rw dans le binaire hormis `RwReal`) : moteur
Criterion maison (classes `CGt…`, `CB3…`). Il garde le pointeur d'écriture
de la liste GE en permanence dans **s5** (registre 21).

| Adresse | Nom (provisoire) | Ce qu'elle fait |
|---|---|---|
| 0x08A36FD0 env. (bloc 0x08A370E8) | `rendu_image` | Ordonne les passes de l'image : 0x08A344F8, 0x08A350EC, 0x08A352E8, 0x089F5920, 0x08A27D0C, 0x08A30FB4, 0x089F5AFC, 0x089F5BF8/0x089F5CE0, 0x08A3628C…, chacune encadrée par 0x08855860/0x08855868 (marqueurs 0 à 6). |
| 0x08842A84 → 0x088439B8 | `dessin_sous_objet` | Un sous-objet (matériau) : texture (0x08A63048), états GE (0x21, 0x22, 0xDF, 0xE0/0xE1, 0xE7, 0x5F, 0xC0), matrices d'os (0x2A/0x2B), VTYPE (0x12), BASE (0x10) et **CALL (0x0A) vers la liste du modèle**. s6 = l'objet (+0x5C drapeaux, +0x5E octet). Appelée de 0x08843D84 et 0x08842A34. ~970 instructions, ~165 flottantes. |
| 0x08841CE0 | ? | Appelée deux fois par `dessin_sous_objet` (0x08842E38, 0x088436E0). |
| 0x08A63048 | `pose_texture` | Texture d'un matériau : appelle 0x08A63180 → 0x08A63984 (écrit 0xA0-0xA7 adresses, 0xA8-0xAF largeurs, 0xB8 tailles, 0xC2 mode, 0xC6/0xC7 filtres, 0x1E activation). |
| 0x08A35C50/0x08A35618/0x08A35A8C/0x08A36048 | ? | Deuxième famille d'appels de listes, sous la chaîne 0x088545F8 → 0x08858680 → 0x088575B8 (à identifier : voitures ?). |
| 0x089F5E94 | ? | Écrit directement sommets/indices/PRIM (2D, effets). |

### Décompilation (Ghidra 12.2 sans interface, 2026-11-15)

Méthode : `tools/ghidra/DecompileAt.java` sur une image mémoire PC (VFPU
remplacé par des NOP, le calcul matriciel VFPU se relit au désassembleur).
Pseudo-C : `out/ghidra/render1.c`, `render2.c` (non versionnés : à refaire
avec la commande de la mémoire « Ghidra headless »).

**`dessin_objet` 0x088439BC** (a0, a1, a2, a3, pile : `modele`) :
`modele+0` nombre de sous-objets (signé, < 0 : rien), `modele+4` tableau de
sous-objets de 0x60 octets. Pose la matrice monde (0x3A, 12 × 0x3B) calculée
en VFPU (caméra 0x08B6B380 × 0x08E3C6E0 × objet), puis `dessin_sous_objet`
pour chaque sous-objet dont `+0x5C & masque de passe` est non nul.

**`dessin_sous_objet` 0x08842A84** (a0 = objet, a1, a2 = sous-objet) :

| Champ du sous-objet | Rôle |
|---|---|
| +0x0C | nombre de lots avec os (0 : maillage simple) |
| +0x30 / +0x3C / +0x40 / +0x4C | lots avec os : sommets, nombres de sommets, os (6 par lot), listes |
| +0x34 | sommets (format 0x122 : UV 16 bits, normale 8 bits, position 16 bits) |
| +0x38 | nombre de sommets (bande de triangles directe si +0x44 = 0) |
| +0x44 | liste de primitives (CALL) |
| +0x54 | ≠ 0 : mélange activé (0x21) |
| +0x5C | drapeaux : 0x2 test d'alpha (0x5F = 0), 0x100/0x200 transparent (0x22, 0xE7, 0xDF 0xAA, couleurs fixes 0x08B6B370/374), masques de passe |
| +0x5E | index de texture : `objet+0x1C+4×index` |

Globaux : 0x08B6B334 ≠ 0 force le chemin à os ; 0x08B6B338 = palette
(couleur de la voiture) ; `objet+0x19` et le niveau 0x08B6B340 décident de
la passe de reflet `0x08841CE0` (environment mapping 0xC0 0x201, mélange 0xAA,
directions 0x08B04D28-3C ou 0x08B6B344-58, matrice via 0x08855BA0).

**Chemin à os de `dessin_sous_objet`** (relu le 2026-11-19, `out/ghidra/cars.c`) :
si 0x08B6B334 ≠ 0, pour chaque lot `i < +0x0C` : 0x2A puis **6 matrices d'os**
(6 × 12 mots 0x2B) ; l'os `k` prend la matrice A (pile 0x250) si
`(+0x40)[6i+k] == 0`, sinon la matrice B (pile 0x210), toutes deux calculées
en VFPU dans la fonction ; puis BASE/VADDR `(+0x30)[i]`, VTYPE 0x14322 et soit
PRIM bande `(+0x3C)[i]` sommets, soit CALL `(+0x4C)[i]`. Sans os forcés
(0x08B6B334 = 0) mais lots présents, les 6 os valent tous la matrice de pile
0x150. Passe de reflet (objet+0x19 ≠ 0 et drapeau de passe) : 0x08841CE0 puis
le même lot redessiné, puis `pose_texture` et l'état du matériau remis.
Fin du chemin simple : 0xDF 0x32, 0xC0 0x100.
Mesure PC (course Compact, 2026-11-19) : `dessin_sous_objet` écrit encore
~26 % des mots que le cœur 1 décode (~2 800 mots 0x2B par image).

**Plan natif (consigne « rien d'émulé », 2026-11-19)** : `dessin_objet` et
`dessin_sous_objet` en natif qui, au lieu d'écrire ces mots, déposent un
enregistrement (matériau, état, matrice monde, os, maillage) dans un tampon
natif et une seule marque dans la liste (pour garder l'ordre) ; le décodage
pose l'état GE de sortie sans lire les mots et le fil GL dessine le maillage
natif avec les os en uniformes. Vérification PC : mêmes captures à l'octet.

**Voie de dessin native (conception, 2026-11-19)** : commune aux objets posés
(cible 1 sur la Vita : ~92 lots 0x116 en place par image, en-tête de
0x08859B08 = BASE/VADDR/VTYPE/PRIM bande sur les sommets statiques + triangles
découpés à part) puis aux voitures. Le code natif du jeu (cœur 0) n'écrit
plus les mots d'état ni le PRIM : un NOP marqué (0xCA8xxx) garde l'ordre dans
la liste et un enregistrement (clé de matériau = modèle + texture + alphas
globaux, matrice monde en flottants, adresse et nombre de sommets) va dans un
tampon natif. Le décodage (cœur 1) traduit la clé en matériau préparé une
fois (texture liée, états, variante de programme, uniformes fixes) et ajoute
un dessin au cadre sans lire la mémoire du jeu ; le fil GL dessine depuis la
géométrie statique en tampon GPU. L'état GE laissé par l'objet est remis par
le décodage d'après le matériau (registres posés directement) pour les
dessins décodés qui suivent.

**`pose_texture` 0x08A63048 → 0x08A63984** (texture : +0x08 palette, +0x0C
largeur, +0x10 hauteur, +0x38 niveau 0, +0x84 format, +0xB0 nombre de
palettes, +0xB1 palette choisie, +0xB2 niveaux de mip, +0xB4+4i adresses des
niveaux, +0xDC+4i largeurs, +0x104 swizzle). Formats 4 et 5 : palette de 16
ou 256 couleurs chargée (0xB0/0xB1/0xC4/0xC5). Garde la dernière texture en
0x08BB5340.

**`passe_piste` 0x08A352E8** (a0 = scène ; appelée par `rendu_image`
0x08A36D78) : 17 tronçons, `scene+0x9C+4i`, actifs si `scene+0x78+2i & 3`.
Par tronçon : listes toutes prêtes CALLées directement `+0xCB4` (sol et
décors fixes, les grosses listes avec BBOX, matrices et textures),
`+0xD24`, `+0xDF4` (selon visibilité), `scene+0x1E8+0xD84` (ciel ?) ; grille
d'objets placés `+0xE30/+0xE38` taille de case, `+0xE40/+0xE44` nombre de
cases, `+0xE48` listes d'instances (mot : index 16 bits, 0x20000 drapeau),
`+0xE4C` deuxième liste (toujours dessinée si 0x08BADF44) ; instances de 0xA0
octets à `+0x50` : +0x40 modèle, +0x44, +0x48 sommets (format 0x116), +0x50-58
position, +0x60-68 échelle, +0x70-7C sphère/distance, +0x88 index de matrice
(`*(0x08D5A8B4+8) + 0x28 × index`), +0x8C liste. Test de visibilité
0x08A40238, niveau de détail 0x088591B8, dessin 0x08859B08 (modèle) ou
direct (BASE/VADDR/VTYPE 0x116/CALL). Caméra : 0x088586C4(0x08BF9B80, 1, …),
0x0884C8C8 / 0x0884C9C0 (début/fin), 0x0884CA3C (matrice d'instance).
