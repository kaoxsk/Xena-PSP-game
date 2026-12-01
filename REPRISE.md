# Reprendre le portage Xena

Le projet vise SLES-54541 PAL 1.02 et PPSSPP sur iPhone sans JIT. Cette branche contient le socle public, les correctifs PS2RC et les outils et tests réutilisables. Le profil expérimental complet de Xena est conservé dans l'espace privé Codex, dans `/workspace/xena-private-reprise/profile`. L'ISO, les ressources, les sources générées, les traces, les sauvegardes et les exécutables de Xena restent également dans l'espace de compilation privé.

## État vérifié

- **Linux.** Le moteur lit ses ressources, initialise son module audio et atteint le menu « Start a Game ». L'essai de référence a compté 2 078 mises à jour sur 60 secondes virtuelles.
- **Graphismes.** Le rejeu des commandes VIF1 et GIF, avec un interpréteur VU1 expérimental, rend lisibles le choix de langue et l'invite de sauvegarde. Le flux Linux transmet les commandes à une fenêtre pendant l'exécution. L'essai avec événements clavier a présenté 44 images et confirmé le passage au français puis l'ouverture de l'invite de sauvegarde, à environ 2 images par seconde. Le décodeur de mémoire graphique couvre les formats PSMCT32, PSMCT16, PSMCT16S, PSMT8 et PSMT4 utilisés dans les essais. La prise en charge des tests d'alpha et des chemins graphiques reste partielle.
- **Traitement graphique en C.** Sur la capture privée jusqu'à l'image 940, les sorties XGKICK et DIRECT ont les mêmes octets avec le code C et le modèle Python. La fenêtre Linux a présenté 31 images au test de menu à environ 3,1 images par seconde. Un essai long a rendu 289 images à environ 2,1 images par seconde et atteint le menu principal. Cinq images choisies du parcours sont identiques aux références. Les tests synthétiques de traitement VIF1/VU1 et d'IOP ont aussi passé sous PPSSPP 1.20.4 sur Linux en mode interpréteur.
- **Commandes et carte mémoire.** Un essai Linux affiche le français et l'invite de sauvegarde correspondante. Xena crée ses fichiers initiaux sur une carte de test, puis retrouve le répertoire et relit ses métadonnées au second démarrage. La progression en jeu et les actions du chakram restent à vérifier.
- **PSP.** Dans l'interpréteur IR de PPSSPP 1.20.4 sur Linux, le mode logiciel à 240 × 136 affiche « Start a Game » avec le rendu actif depuis le démarrage. Un essai sans rendu passe les validations, termine la préparation de l'introduction, charge le premier niveau et poursuit ses mises à jour. L'affichage pendant l'introduction et la jouabilité sur iPhone restent à valider.
- **GitHub Actions.** Le workflow compile l'exemple PS2RC, teste le traitement IOP et graphique sur données synthétiques et vérifie les pixels en modes GE, logiciel et logiciel agrandi dans PPSSPP avec `-i`. [Workflow public](https://github.com/kaoxsk/Xena-PSP-game/actions/workflows/recon.yml)

Un essai PSP en mode interpréteur avec le traitement graphique désactivé a franchi la sélection de langue et exécuté 56 mises à jour de la boucle du menu entre les images 926 et 980. L’accélération de deux attentes du jeu avance le temps virtuel jusqu’au prochain événement du noyau. La première vérifie aussi que le jeu n’a pas installé de callback dans la boucle. Avec le rasteriseur logiciel activé à l'image 923, un second essai a rendu 11 images et terminé 10 mises à jour avant la limite 934. Il a révélé huit demandes de textures hors des dimensions acceptées par le GE. Le décodeur réduit maintenant les textures de 1 024 texels à 512 sur l’axe concerné et réajuste les coordonnées UV. Un nouvel essai est passé de huit à zéro demande non résolue sur cette séquence. Xena a lu les entrées Haut et Croix dans le menu.

L'optimisation VU1 emploie les calculs flottants simples de la PSP pour les cas ordinaires. Les résultats proches des limites de représentation sont recalculés avec la précision du modèle de référence. En rejouant des portions des écrans de démarrage et du menu principal dans PPSSPP sans JIT, la durée mesurée dans la PSP émulée pour le traitement VIF1 est passée de 15,3 à 2,8 secondes. Les empreintes des 2 053 paquets XGKICK et des 4 421 paquets DIRECT sont identiques. Sur Linux, le rejeu intégral jusqu'à l'image 940 retrouve les mêmes octets. Le rasteriseur accélère aussi les aplats opaques et le GE active le découpage dans chaque liste de dessin.

Avec le rendu à 240 × 136 actif depuis le démarrage, l'interpréteur IR entre dans la boucle du menu principal à l'image 926 et termine dix mises à jour avant la limite fixée à 934. La copie directe vers le tampon d'affichage PSP affiche le menu qui manquait dans la capture de l'essai avec agrandissement par le GE. Le runtime compte 280 images présentées et aucune demande de texture non résolue. Le rasteriseur à pleine définition atteint aussi la première mise à jour du menu principal avant la limite de temps du lanceur. Le message interne « Loading Map » apparaît avant le menu principal.

## Reconstruire depuis un dossier vide

Ces commandes sont destinées à une session Codex Cloud ou à un autre environnement Linux de compilation. Le propriétaire fournit son ISO et le dossier de profil expérimental dans cet environnement privé. La branche de travail est `xena/recon`. PS2RC doit être un clone Git contenant la révision testée `8cd56bb6feee32f963d6e430ff0eda85565d1005`. Il faut Python 3.11 ou plus, Git, tar, make, GCC et les en-têtes zlib pour Linux.

Le profil attendu contient `hooks.def` pour les appels interceptés, `callbacks.txt` pour les adresses des appels indirects, `mmio.txt` pour les accès matériels et `hle_xena_cd.c` pour les échanges CD/DVD, SIF et IOP. Dans un nouvel espace Codex, il faut fournir ce dossier privé en plus de l'ISO. Le fichier optionnel `wait-loops.toml` contient une table `[[wait]]` par boucle validée. Chaque table donne son `address` dans le code PS2. Si elle fournit un `callback_gp_offset`, l’accélération s’applique uniquement lorsque le pointeur du callback vaut zéro. Avec GitHub seul, l'analyse initiale reste utilisable via `tools/recon.py` et la CI publique reste reproductible.

L'option `--callback-log` accepte un journal privé d'un précédent essai, et peut être fournie plusieurs fois. Elle retrouve les points d'entrée signalés comme manquants par PS2RC et vérifie leur prologue dans l'ELF d'origine avant de les inclure dans la traduction. Les ajouts de cet essai figurent dans `callbacks-from-logs.txt` dans le dossier privé.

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

Un second essai en direct a atteint le menu principal et réalisé 19 mises à jour avant la limite de l'image 941. Il a rendu 289 images à environ 1,6 image par seconde. L'image 926 est identique à celle du rejeu hors ligne de référence. Les premiers écrans du parcours fixé ont donné les mêmes pixels après les optimisations de rastérisation.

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

Le mode expérimental `--psp-software-half` dessine à 240 × 136 et double chaque pixel horizontalement et verticalement dans le tampon d’affichage PSP. Il réduit le coût du dessin logiciel en échange d’une image moins détaillée. GitHub Actions vérifie le tampon d’affichage sur un exemple synthétique.

Ajouter `--psp-software --frames 12` pour refaire l'essai des premières images du menu avec le rasteriseur logiciel PSP. Avec `results=1`, PS2RC enregistre une capture `shot_*_results.bmp` lors de la sortie du test. Un scénario de commandes PSP peut être fourni avec `--pad '0.18-0.24:0020,0.32-0.48:4000'`. La configuration du paquet contient alors une pression sur Droite, puis sur Croix, en temps virtuel.

Le profil utilise l'ordre des octets de `scePadRead` fourni par PS2RC. Une sonde du moteur a confirmé que cet ordre produit le bit de validation du menu quand Croix est enfoncée, puis le relâchement à l'image attendue. L'inversion essayée précédemment transforme Croix en direction et empêche le scénario de démarrage d'atteindre le menu principal au moment prévu.

Pour vérifier la boucle du menu, ajouter `--psp-headless --frames 980` et fournir la séquence ci-dessous à `--pad`. L'essai réussi s'arrête à la limite prévue avec `result=main_loop` et un nombre positif de mises à jour.

```text
0.3-0.8:4000,1-1.5:0008,2-2.5:4000,3-3.5:0008,5-5.5:4000,8-8.5:0008,12-12.5:4000,18-18.5:0008
```

Pour reproduire la capture du menu principal, utiliser le même scénario de boutons et remplacer `--psp-headless --frames 980` par `--psp-software --psp-render-from 923 --frames 934`. Ce diagnostic charge les données graphiques dès le démarrage et diffère les dessins et l’exécution du microcode VU1. Il sert à examiner le menu principal sans attendre le rendu de chaque écran de démarrage.

Pour reproduire l'essai avec le rendu actif dès le départ, remplacer les options de rendu différé par `--psp-software-half --frames 934` et lancer PPSSPP avec `-r` pour choisir l'interpréteur IR.

Pour passer le menu principal dans l'interpréteur IR, lancer le paquet privé avec `--psp-headless --frames 1400` et le scénario suivant. Les appuis espacés à 21, 22 et 23 secondes virtuelles laissent les transitions du menu se terminer. Le journal distingue le chargement du décor du menu et celui de l'introduction. Lors de ce deuxième chargement, la préparation de la scène a révélé un appel indirect dont l'entrée manquait à la traduction. Le profil de reprise privé contient cette entrée vérifiée dans l'ELF.

```text
0.3-0.8:4000,1-1.5:0008,2-2.5:4000,3-3.5:0008,5-5.5:4000,8-8.5:0008,12-12.5:4000,18-18.5:0008,18.75-19.30:4000,19.65-20:4000,21-21.30:4000,22-22.30:4000,23-23.30:4000,24-24.30:4000,25-25.30:4000,26-26.30:4000
```

La traduction révisée et la désactivation du décodage DMA graphique en mode diagnostic ont permis de terminer l'introduction. L'appui à 25 secondes lance la scène du premier niveau. L'essai privé a terminé sa préparation à 26,036 secondes virtuelles et compté 78 mises à jour supplémentaires après l'image 1319 avant de rencontrer un nouvel appel indirect. Avec le rendu actif pendant l'introduction, une chaîne DMA VIF1 indique une adresse non mappée et l'essai s'arrête pendant la préparation de cette scène. Les journaux détaillés sont conservés dans l'espace privé.

Pour isoler le défaut graphique GE, une capture privée des commandes à la sortie du jeu sous PPSSPP a été rejouée sous Linux. Les deux décodeurs ont produit les mêmes 9 075 écritures de registres GIF et les mêmes données de texture. Les six transferts ont donné les mêmes octets en mémoire GS. Le rejeu sous Linux et le rasteriseur logiciel sur PSP retrouvent des éléments du menu sur ces premières images.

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
| `runtime/gif.c`, `runtime/gs_texture.c` | Décodage GIF, transferts vers les 4 Mio de mémoire GS et décodage de textures |
| `runtime/psp/gs_psp.c` | Soumission des triangles et sprites, mise en cache des textures et présentation sur PSP |
| `runtime/gs_raster.c` | Rastérisation logicielle des mêmes triangles pour le diagnostic PSP |

## Suite technique

1. Corriger le rendu du texte du menu dans le moteur GE et comparer la profondeur, le mélange alpha et les coordonnées de texture à la référence logicielle.
2. Vérifier l'affichage et l'entrée en partie dans PPSSPP. Mesurer la mémoire, le temps par image et l'avancement du noyau avec l'interpréteur. Le rejeu logiciel sert de référence Linux.
3. Raccorder la sortie SPU2 à l'audio PSP et valider le mixage. Tester les déplacements, les combats et le chakram, notamment les combinaisons SELECT + Triangle pour L3 et SELECT + Cercle pour R3 déjà proposées par PS2RC.
4. Vérifier l'entrée en partie, une sauvegarde de progression et son rechargement, puis faire un essai dans PPSSPP sur iPhone. Construire les paquets de Xena en privé à partir de l'ISO du propriétaire.
