# Portage expérimental PS2 → PSP

Le projet vise le disque européen SLES-54541 PAL 1.02 pour PPSSPP sur iOS en mode interpréteur. Le prototype Linux atteint la première scène et un visualiseur affiche les premiers écrans pendant son exécution.

[Guide de reprise et de reconstruction privée](REPRISE.md)

## État des essais

- Le [workflow PSP initial](https://github.com/kaoxsk/Xena-PSP-game/actions/runs/46281918973) a compilé et démarré l'exemple de PS2RC sous Linux, puis a produit son EBOOT.PBP.
- Le [workflow de reconnaissance](https://github.com/kaoxsk/Xena-PSP-game/actions/workflows/recon.yml) fabrique sa propre ISO de test avec l'exemple public. Il vérifie l'analyse, l'extraction, le profil généré et le démarrage Linux. Son artefact PPSSPP contient l'exemple public.
- Dans Codex Cloud, le test sur ISO synthétique et la compilation PSP de l'exemple ont réussi. PPSSPP 1.20.4 sous Linux en mode interpréteur a exécuté les 60 itérations attendues et signalé `result=main_loop`.
- L'analyse privée du disque confirme les 460 fichiers, la taille de l'exécutable et les bornes ELF du profil. Le segment chargeable contient une section `.vutext` après `.text`. Pour la traduction EE initiale, le microcode reste dans les données invitées. Les sections DVP non chargeables sont recensées séparément.
- La compilation Linux expérimentale démarre le jeu et passe l'initialisation du noyau (`_InitSys`) et du bus SIF via les modèles PS2RC. Une adaptation privée de la lecture CD/DVD permet au jeu de parcourir ses secteurs ISO9660. Le jeu détecte une manette et initialise une carte mémoire de test.
- Le module IOP du système de fichiers RenderWare est recompilé depuis le disque dans l'espace privé. Il répond aux appels RPC testés. Le prototype transfère les données et signale la fin de lecture au programme PS2. Le jeu configure le mode PAL et lance des transferts GIF et VIF.
- Le prototype Linux relie le module audio à un modèle SPU2 et fait avancer ses minuteries avec le temps virtuel. Après adaptation de l'interruption du compteur matériel EE, le jeu a chargé les ressources de l'interface, les scripts de démarrage et la première carte.
- Un essai privé borné à 60 secondes virtuelles a compté 2 078 appels à la routine de mise à jour de la scène et confirmé que le jeu lisait des pressions simulées pendant cette phase.
- Le prototype privé rejoue les transferts VIF1 et exécute un sous-ensemble du microcode VU1 pour obtenir les sommets envoyés au GS. Le rendu logiciel hors ligne affiche le choix de langue, l'invite de création d'une sauvegarde et des éléments de l'interface après chargement de la carte, avec des textures directes et à palette. Le rendu en temps réel, l'audio et le fonctionnement sur PSP restent à valider.
- Un appui simulé sur Droite puis Croix a sélectionné le français, confirmé par le texte de l'invite suivante. Xena a créé ses fichiers initiaux sur une carte mémoire Linux de test. Un second démarrage a retrouvé ces fichiers et relu les métadonnées. La sauvegarde et le rechargement de la progression en cours de partie restent à valider.
- Le runtime Linux transmet les commandes graphiques au visualiseur à la fin de chaque image. Le traitement VIF1 et VU1 en C produit les mêmes paquets GIF que le modèle Python sur la capture testée. La fenêtre affiche le menu de langue et l'invite de sauvegarde à environ 3 images par seconde. La rastérisation reste en Python et le dessin PSP reste à intégrer.

## Analyse privée sur Codex Cloud

Le script s'exécute dans une session privée de Codex, avec Python 3.11 ou plus, pyelftools 0.32 et PS2RC v0.2.1 (commit `8cd56bb6feee32f963d6e430ff0eda85565d1005`). Placer l'ISO dans l'espace privé de la session. Garder le répertoire de travail et les résultats hors de tout dépôt Git. Les compilations CI publiques utilisent exclusivement le programme d'exemple.

```sh
PYTHONPATH=/chemin/vers/PS2RC python3 tools/recon.py /chemin/prive/disque.iso \
  --work /tmp/ps2-recon
```

Sans option, le script écrit `recon.json`. Il confirme BOOT2, VER et VMODE, et compare les dimensions du fichier et de l'ELF avec le relevé initial. Il indique les instructions décodées, les indices d'appels système et d'accès matériels, les fichiers candidats IOP et Lua, les marqueurs ELF et les paquets VIF MPG plausibles. Une instruction peut être mal classée si la section code contient des données. Un nom, un motif ou un chargement d'adresse demande une vérification par désassemblage ou par trace d'exécution.

Avec `--extract` et un nouveau dossier, le script extrait les fichiers, conserve les indices de secteurs pour le runtime et écrit un `pack.toml` privé fondé sur l'ELF mesuré, avec son SHA-256. Avec `--host`, il enchaîne sur la traduction exacte `v0`, la compilation Linux et un essai borné, avec des journaux privés. Le profil initial requiert une section `.text` et un seul segment chargeable. Une section exécutable supplémentaire non reconnue appelle un examen du rapport avant traduction.

### Capture graphique sous Linux

`patches/ps2rc-gs-capture.patch` s'applique à la révision PS2RC indiquée ci-dessus avant la compilation du runtime hôte. Pour enregistrer les entrées du GS et du VIF1, lancer le runtime avec `PS2RC_GS_CAPTURE` pointant vers un nouveau fichier `.ps2g` dans l'espace privé. `PS2RC_GS_LAST_FRAME` fixe la dernière image à capturer et vaut 1 024 par défaut. La capture s'arrête sur une erreur explicite si elle dépasse 48 Mio. Garder les traces et les images dans l'espace privé, car elles peuvent contenir des textures, du microcode et d'autres données du jeu.

`python3 tools/gs_trace.py /chemin/prive/trace.ps2g` lit les paquets GIF directs et établit les comptes des commandes VIF1, des écritures de sommets et des transferts de textures. `--through-frame` borne ce relevé. Ce décodeur ne lance pas le microcode vectoriel. Le workflow public enregistre et relit un transfert graphique synthétique, puis vérifie la compilation PSP de l'exemple public.

## Décisions de portage à valider sur le disque

- **Exécution EE et IOP.** Relever le premier blocage sous Linux. Résoudre les ambiguïtés de découverte de fonctions et les accès GS, DMA, VIF et SIF au fil des traces. Identifier les serveurs RPC et séparer les modules IOP standard des modules spécifiques. Le recompileur IRX et le modèle SPU2 de PS2RC offrent deux points de départ pour l'audio.
- **Graphismes.** PS2RC modélise certains registres et flux DMA. Le rendu de son pack de référence est une adaptation du moteur de ce jeu. Les marqueurs RenderWare sont une piste pour trouver une frontière de rendu dans le SLES-54541. Vérifier les structures, les pipelines et l'usage de VU1 avant de réutiliser une interface de ce pack. PS2RC traduit les instructions VU0 en mode macro et dispose d'outils pour le microcode VU0.
- **Entrées, sauvegardes et ressources.** Identifier l'interface manette et les accès aux fichiers. Tester ensuite jeux de commandes, sauvegarde et rechargement, et langues. Le remapping de PS2RC offre déjà un point de départ avec SELECT + Triangle pour L3, SELECT + Cercle pour R3 et les combinaisons L2/R2. Vérifier les actions du chakram et les pressions simultanées en jeu.
- **PPSSPP sur iOS.** Tester l'exemple public avec l'interpréteur. Pour le jeu, viser d'abord le démarrage, puis le rendu, l'audio, les commandes et la progression. Le backend PSP de PS2RC sait reconnaître un émulateur et son aide noyau est facultative. PPSSPP ne fournit pas la Media Engine. Les chemins d'exécution retenus et la consommation de RAM doivent être mesurés sur le build destiné à l'iPhone.

```
Based on PS2RC by SandstoneDev
https://github.com/SandstoneDev/PS2RC
Community: https://discord.gg/wV8x46ZTDu
```

Méthode de portage et notes techniques consultées dans [Universal PS2 Recompiler](https://github.com/SandstoneDev/universal-ps2-recompiler). Voir [LICENSE](LICENSE) et [NOTICE.md](NOTICE.md).
