# Reprendre le portage Xena

Le projet vise SLES-54541 PAL 1.02 et PPSSPP sur iPhone sans JIT. Cette branche contient le socle public, les correctifs PS2RC et les outils et tests réutilisables. Le profil expérimental complet de Xena est conservé dans l'espace privé Codex, dans `/workspace/xena-private-reprise/profile`. L'ISO, les ressources, les sources générées, les traces, les sauvegardes et les exécutables de Xena restent également dans l'espace de compilation privé.

## État vérifié

- **Linux.** Le moteur lit ses ressources, initialise son module audio, charge la première carte et répète la routine de mise à jour. L'essai de référence a compté 2 078 mises à jour sur 60 secondes virtuelles.
- **Graphismes.** Le rejeu des commandes VIF1 et GIF, avec un interpréteur VU1 expérimental, rend lisibles le choix de langue et l'invite de sauvegarde. Le flux Linux transmet les commandes à une fenêtre pendant l'exécution. L'essai avec événements clavier a présenté 44 images et confirmé le passage au français puis l'ouverture de l'invite de sauvegarde, à environ 2 images par seconde. Le décodeur de mémoire graphique couvre les formats PSMCT32, PSMCT16, PSMCT16S, PSMT8 et PSMT4 utilisés dans les essais. La prise en charge des tests d'alpha et des chemins graphiques reste partielle.
- **Traitement graphique en C.** Sur la capture privée jusqu'à l'image 940, les sorties XGKICK et DIRECT ont les mêmes octets avec le code C et le modèle Python. La fenêtre Linux a présenté 31 images au test de menu à environ 3,1 images par seconde. Un essai long a rendu 289 images à environ 2,1 images par seconde, chargé la carte, puis atteint 19 mises à jour de la scène. Cinq images choisies du parcours sont identiques aux références. Les tests synthétiques de traitement VIF1/VU1 et d'IOP ont aussi passé sous PPSSPP 1.20.4 sur Linux en mode interpréteur.
- **Commandes et carte mémoire.** Droite puis Croix valide le français. Xena crée ses fichiers initiaux sur une carte de test sous Linux, puis retrouve le répertoire et relit ses métadonnées au second démarrage. La progression en jeu et les actions du chakram restent à vérifier.
- **PSP.** Le premier EBOOT de diagnostic de Xena a été compilé dans Codex Cloud et lancé sous PPSSPP 1.20.4 sur Linux avec l'interpréteur et sans module noyau additionnel. Il charge les données de l'exécutable PS2, initialise le noyau simulé, lit des fichiers et termine l'initialisation audio. Il reste à produire un affichage en temps réel et à valider une partie sur iPhone.
- **GitHub Actions.** Le workflow public teste les outils et compile l'exemple PS2RC avec deux modules IOP synthétiques. Le test de suspension et reprise des deux modules a également passé dans un build local de cet exemple lancé sous PPSSPP avec `-i`. [Exécution du workflow](https://github.com/kaoxsk/Xena-PSP-game/actions/runs/46330525311)

## Reconstruire depuis un dossier vide

Ces commandes sont destinées à une session Codex Cloud ou à un autre environnement Linux de compilation. Le propriétaire fournit son ISO et le dossier de profil expérimental dans cet environnement privé. La branche de travail est `xena/recon`. PS2RC doit être un clone Git contenant la révision testée `8cd56bb6feee32f963d6e430ff0eda85565d1005`. Il faut Python 3.11 ou plus, Git, tar, make, GCC et les en-têtes zlib pour Linux.

Le profil attendu contient `hooks.def` pour les appels interceptés, `callbacks.txt` pour les adresses des appels indirects, `mmio.txt` pour les accès matériels et `hle_xena_cd.c` pour les échanges CD/DVD, SIF et IOP. Dans un nouvel espace Codex, il faut fournir ce dossier privé en plus de l'ISO. Avec GitHub seul, l'analyse initiale reste utilisable via `tools/recon.py` et la CI publique reste reproductible.

```sh
python3 -m pip install pyelftools==0.32
python3 tools/run_experiment.py /chemin/prive/Xena.iso \
  --upstream /chemin/PS2RC --profile /chemin/prive/profile \
  --work /tmp/xena-linux --target host --capture
```

Le script extrait le disque, applique les correctifs sur une copie séparée de PS2RC, génère les modules IOP et la traduction EE, compile puis lance le test Linux. `--target prepare` s'arrête avant la traduction EE. Le dossier de travail doit être nouveau. `logs/` contient les sorties des étapes, `host.log` les jalons et `alias.txt` le relevé des accès directs aux adresses matérielles. Avec `--capture`, le script enregistre le flux graphique jusqu'à l'image 940 tout en laissant l'essai Linux poursuivre jusqu'à sa propre limite.

```sh
python3 -m pip install numpy pillow
PYTHONPATH=/tmp/xena-linux/ps2rc python3 tools/gs_preview.py \
  /tmp/xena-linux/graphics.ps2g /tmp/xena-images 6 21 28 926 940
```

### Ouvrir le visualiseur Linux

Le visualiseur requiert NumPy, Pillow et Tkinter avec une session graphique Linux. Le build hôte ci-dessus applique le correctif de transmission en direct. Le visualiseur compile le traitement VIF1 et VU1 avec le compilateur C hôte, lance le jeu et reçoit ses commandes graphiques par un tube privé. `--python-graphics` réactive le modèle de référence pour comparer les résultats.

```sh
PYTHONPATH=/tmp/xena-linux/ps2rc python3 tools/gs_live.py /tmp/xena-linux
```

Utiliser les flèches pour la croix directionnelle, X pour Croix, C pour Rond, Z pour Carré, S pour Triangle et Entrée pour Start. Le clavier envoie les états des boutons au runtime. Pour reproduire l'essai de langue et examiner les images sans fenêtre, utiliser une session bornée.

```sh
PYTHONPATH=/tmp/xena-linux/ps2rc python3 tools/gs_live.py /tmp/xena-linux \
  --headless --frames 35 --pad '0.18-0.24:0020,0.32-0.48:4000' \
  --snapshots 10 14 22 28
```

Les instantanés, les journaux et la carte mémoire de cet essai sont conservés dans son dossier privé `live-*`.

Un second essai en direct a chargé la première carte et réalisé 19 mises à jour de la scène avant la limite de l'image 941. Il a rendu 289 images à environ 1,6 image par seconde. L'image 926 est identique à celle du rejeu hors ligne de référence. Les premiers écrans du parcours fixé ont donné les mêmes pixels après les optimisations de rastérisation.

### Compiler le diagnostic PSP

Pour le diagnostic PSP privé, utiliser PSPSDK. Le build local de référence a utilisé la distribution Linux de PSPDEV `v20261101`. Le workflow public utilise l'image PSPDEV épinglée dans `.github/workflows/recon.yml` et s'en tient à son exemple synthétique.

```sh
export PSPDEV=/chemin/vers/pspdev
export PATH="$PSPDEV/bin:$PATH"
python3 tools/run_experiment.py /chemin/prive/Xena.iso \
  --upstream /chemin/PS2RC --profile /chemin/prive/profile \
  --work /tmp/xena-psp --target psp
PPSSPPSDL -i /tmp/xena-psp/psp-probe/EBOOT.PBP
```

Garder le dossier `psp-probe` entier dans l'espace privé. Le journal `session.log` se trouve à côté de l'EBOOT. Les jalons, la fin du journal et la cause de sortie permettent de distinguer un démarrage, une limite de test et un échec. L'artefact du workflow public est celui de l'exemple PS2RC.

## Points d'entrée dans le code

| Fichier | Rôle |
| --- | --- |
| `tools/run_experiment.py` | Reconstruire les essais Linux et PSP à partir de l'ISO privée |
| `packs/SLES-54541_v1.02/` | Profil de départ public de l'édition européenne |
| `runtime/hle_iop_host.c` | Contextes d'exécution et allocation sur Linux et PSP |
| `patches/` | Chargement IRX, interruptions des compteurs EE et capture graphique |
| `tools/gs_trace.py`, `tools/vu_replay.py`, `tools/gs_vram.py`, `tools/gs_preview.py` | Décodage du flux, exécution VU1 expérimentale et rendu logiciel hors ligne |
| `tools/gs_live.py` | Fenêtre de diagnostic Linux branchée sur le flux graphique et commandes clavier |
| `runtime/vif1.c`, `runtime/vu1.c` | Traitement portable des commandes VIF1 et du microcode VU1 jusqu'à la sortie GIF |

## Suite technique

1. Relier les sorties GIF du traitement C aux transferts de textures et aux primitives du moteur graphique PSP. Utiliser le menu de langue et l'image 926 après chargement de la carte comme références privées.
2. Vérifier l'affichage et l'entrée en partie dans PPSSPP. Mesurer la mémoire, le temps par image et l'avancement du noyau avec l'interpréteur. Le rejeu logiciel sert de référence Linux.
3. Raccorder la sortie SPU2 à l'audio PSP et valider le mixage. Tester les déplacements, les combats et le chakram, notamment les combinaisons SELECT + Triangle pour L3 et SELECT + Cercle pour R3 déjà proposées par PS2RC.
4. Vérifier l'entrée en partie, une sauvegarde de progression et son rechargement, puis faire un essai dans PPSSPP sur iPhone. Construire les paquets de Xena en privé à partir de l'ISO du propriétaire.
