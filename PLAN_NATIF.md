# Plan : Burnout Legends en natif (méthode de Doro / Silent Hill)

Écrit la nuit du 26 au 27 novembre 2026. Base : le profil du code du jeu dans
la vraie course du joueur (Road Rage, Silver Lake, voiture Super, version
gxm15prof, 27 tranches de 5 s, ~22 ms par image sur le cœur 0).

## 1. Où part le temps du cœur 0 dans ta course

| Sous-système | Part | ≈ ms par image | État aujourd'hui |
|---|---|---|---|
| Rendu : voitures, objets, particules, matrices, marques de pneus | 27,7 % | ~6,1 | voitures et objets en enregistrements natifs ; particules et matrices en code traduit |
| Rendu : passes et effets (0x089F…, 0x08A1C…-0x08A37…) | 5,6 % | ~1,2 | en partie natif (piste) |
| Rendu : textures (0x08A63…) | 1,0 % | ~0,2 | appel de texture porté pour les voitures |
| Son : moteur du jeu (séquenceur, mélangeur, voix) | 11,5 % | ~2,5 | SND_SAS natif sur le cœur 3 ; séquenceur SND en code traduit |
| Collisions et visibilité (0x08A3A…-0x08A42…) | 6,5 % | ~1,4 | code traduit |
| Voitures : physique et IA (0x0897…-0x0898…) | 2,7 % | ~0,6 | code traduit |
| Divisions 64 bits, texte | 3,0 % | ~0,6 | divisions natives |
| Autre (longue traîne) | 5,8 % | ~1,3 | code traduit |
| Appels système et attentes (mise en file GE, son, synchro) | 36,2 % | ~8 | hôte (dont ~2 ms mal attribués après la mise en file) |

**Lecture :** comme chez Doro, le cœur du jeu passe surtout son temps à
**préparer le rendu** (~7,5 ms), pas à simuler (~2 ms). Le 60 i/s (16,7 ms)
passe d'abord par là.

## 2. L'architecture visée (celle de Doro)

1. Le fil du jeu (cœur 0) garde la logique du jeu : quels objets sont
   visibles, quelles passes dessinent quoi. Mais au lieu de fabriquer des
   commandes GE, chaque fonction de dessin **écrit une copie des données de
   l'image dans un paquet** : matrices, os, matériaux, lumières, quads de
   particules.
2. Les données fixes (sommets, index des modèles) sont des copies hôtes,
   faites une fois.
3. Un autre cœur dessine **uniquement à partir du paquet** : il ne lit plus la
   mémoire du jeu et n'exécute pas son code.
4. Deux paquets en alternance (l'image N se dessine pendant que N+1 se
   remplit) : pas d'image de retard en plus par rapport à aujourd'hui.
5. Piège noté par Doro : un repère « déjà dessiné » doit suivre le numéro du
   paquet, pas le compteur d'images affichées.

Chez nous, les voitures et les objets suivent déjà ce principe (les
« enregistrements »). Il faut l'étendre, et surtout **réécrire à la main**
les fonctions de dessin du jeu qui restent en code traduit. Les conversions
automatiques (`to_native.py`) ont été mesurées plus lentes que le code
traduit (gxm18) : elles ne comptent pas comme du natif.

## 3. L'ordre de travail

Chaque étape : réécriture à la main en C à partir du code du jeu (Ghidra +
désassemblage VFPU), **vérifiée sur PC appel par appel contre le code du jeu**
(mêmes mots, mêmes registres, même mémoire) et par captures identiques à
l'octet, puis mesurée.

| # | Étape | Fonctions | Gain attendu (cœur 0) |
|---|---|---|---|
| 1 | Particules en paquet | 0x088486D8 (+ 0x08847E88, 0x08847F34) | ~0,9 ms |
| 2 | Matrices et vue | 0x088586C4, 0x08855C58, 0x08855BA0 | ~1,2 ms |
| 3 | Marques de pneus | 0x0884AB9C | ~0,35 ms |
| 4 | Voitures : calcul des os et état sur le cœur 1 (le cœur 0 ne copie que les entrées) | car_native.cpp | ~0,5-1 ms |
| 5 | Passes et effets | 0x089F5…, 0x0884FEE0, 0x0884DFFC, 0x08A27D0C… | ~1,2 ms |
| 6 | Mise en file GE : plus de liste GE à copier quand tout le rendu passe par des paquets | burnout_hle.cpp | ~1,5 ms |
| 7 | Son : séquenceur SND natif | 73 fonctions (0x08A66…-0x08A7E…) | ~1-2 ms |
| 8 | Collisions et visibilité | 0x08A3C868, 0x08A4069C, 0x08A3F3AC… | ~1,4 ms |
| 9 | Physique et IA des voitures | 0x0897…-0x0898… | ~0,6 ms |

Les étapes 1 à 6 visent ~6 ms de cœur 0 : de ~21 à ~15-16 ms par image dans
ta course, soit le 60 i/s. Les étapes 7 à 9 donnent de la marge.

## 4. Honnêteté sur la durée

Chaque étape demande de lire le code du jeu (dont le VFPU, que Ghidra ne lit
pas), de le réécrire et de le vérifier : de quelques heures (particules) à
plusieurs jours (son, collisions). L'ensemble prend des semaines.

## 5. Étape 1 (particules) : ce qui est établi (nuit du 26 au 27)
- 0x088486D8 (4 492 octets, ~1 120 instructions, 114 VFPU), appelée deux fois
  par système depuis 0x08848174. a0 = liste de particules (a0[0] tableau,
  pas 0x30 ; a0[1] nombre), a1 = réglages du système (0x40-0x6C : trois
  couleurs RVBA pour l'interpolation sur la vie ; 0xB4/0xB8 : durée de vie et
  seuil ; 0xBC : temps ; 0xC0-0xD0 : profondeurs et taille ; 0xB0 : genre,
  5 = taille par particule ; 0x38 : texture ; 0xF8 : mode de mélange).
- Par particule : âge = a1+0xBC − p+0x0C, rejet si hors ]0, durée[ ; position
  monde (p+0x10..) transformée par la matrice vue-projection (vtfm4 depuis
  0x08BF9B80+1264.., copiée en pile 128-176) ; tests de profondeur
  (0x08BF9FC0+0xB4/0xB8) et d'écran ; couleur interpolée entre les trois
  couleurs ; 4 sommets de sprite de 10 octets (u16 u, u16 v, s16 x, y, z) écrits
  au pointeur 0x08BC3518 (avancé), et dans la liste (s5) : 0x55/0x58 (couleur),
  BASE/VADDR, PRIM sprites 0x04040004 par groupe de 4.
- Coût : 84 % du temps dans les blocs 0x08848A88-0x08848AD0 (le test d'âge et
  le début de la projection de chaque particule) : la plupart des particules
  sont rejetées tôt. Une version écrite à la main doit garder ce chemin court.
- Contrôle : `full_check_start/end` compare toute la RAM et tous les
  registres ; une version écrite à la main ne reproduit ni les registres de
  travail ni la pile morte : il faut un mode de contrôle « appel » (RAM hors
  pile sous sp, registres conservés s0-s8/sp/ra, f20-f30, v0/v1).
- Références : `out/ghidra/particles.c` (structure, sans le VFPU),
  `out/research/particles_asm.txt` (désassemblage), `particles_run` dans
  native_funcs.cpp (conversion mécanique exacte, à lire pour le VFPU).
