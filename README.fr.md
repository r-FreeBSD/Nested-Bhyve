# bhyve imbriqué, FreeBSD uniquement

[🇬🇧 English](README.md) · [🇮🇹 Italiano](README.it.md) · 🇫🇷 Français · [🇩🇪 Deutsch](README.de.md) · [🇪🇸 Español](README.es.md)

Guide d'installation pas à pas, en langage simple : [🇬🇧](docs/install-en.md) · [🇮🇹](docs/install-it.md) · [🇫🇷](docs/install-fr.md) · [🇩🇪](docs/install-de.md) · [🇪🇸](docs/install-es.md)

L'hôte est FreeBSD et exécute bhyve. L'invité externe est un FreeBSD standard qui exécute son propre bhyve, c'est-à-dire l'invité interne. L'hyperviseur de l'hôte est `vmm-restore.ko`, compilé à partir de cette arborescence. Le `/usr/sbin/bhyve` du système reste en place. Le bhyve de cette arborescence s'installe dans `/usr/local/nested-vmm`.

Les sources sont les fichiers du VMX imbriqué, plus les fichiers de `vmm`, `libvmmapi`, `bhyve` et `bhyvectl` avec lesquels ils sont compilés. Les en-têtes du noyau et `genassym.sh` viennent du `/usr/src` de l'hôte.

## Licence

Les fichiers créés pour ce projet sont sous licence BSD-2-Clause ; voir [`LICENSE`](LICENSE). Les fichiers FreeBSD importés conservent les avis et conditions de `src/COPYRIGHT` et de leurs en-têtes. Les fichiers VMX dérivés d'ACRN conservent leurs avis BSD-3-Clause. `src/contrib/lib9p` conserve aussi ses avis propres, y compris les conditions MIT de libixp. La licence à la racine ne remplace pas ces licences par fichier.

> La version de référence est la version anglaise ([README.md](README.md)). En cas de différence, c'est elle qui fait foi.

## État

| Étape | État |
|---|---|
| Syntaxe shell, politique polkit, règles de privilèges (`tests/lint.sh`) | Réussit sous Linux. |
| Vérification de compilation avec les en-têtes de FreeBSD 15.1 (`tests/syntax-15.1.sh`) | Réussit sous Linux avec `gcc -fsyntax-only` sur `releng/15.1` : toutes les sources du module, libvmmapi, bhyve, bhyvectl et l'assistant de chargement. Ce n'est pas une vraie compilation : rien n'est lié, et FreeBSD compile avec clang. Les fichiers du noyau utilisent les options du GENERIC de release et échouent sur les variables inutilisées, comme le ferait une compilation du module avec `-Werror`. |
| Compilation sur FreeBSD 15.1 (`build.sh`) | Pas lancée à la main. Le job CI `freebsd-15-1` la lance dans une VM FreeBSD 15.1. |
| Installation et chargement dans une VM de test FreeBSD 15.1 | Chargement réussi. La VM de test tournait elle-même sous Linux/KVM ; cela ne valide donc pas un hôte FreeBSD sur matériel réel. |
| Premier invité FreeBSD imbriqué | Démarré et a signalé VMX, EPT et unrestricted guest. |
| Niveau imbriqué supplémentaire (L3) | Échec du test : son lancement a fait planter le noyau du premier invité FreeBSD imbriqué avant le démarrage du micrologiciel. |

**Utilisation prévue :** la configuration cible est un vrai hôte FreeBSD exécutant un invité FreeBSD externe, qui lance ensuite son propre invité bhyve. Le premier invité imbriqué a démarré dans notre test FreeBSD virtualisé ; cette configuration est donc censée fonctionner sur un hôte FreeBSD compatible sur matériel réel, mais cela n’a pas encore été vérifié. L’essai supplémentaire L3 ne fait pas partie de ce résultat attendu et reste non vérifié : il a fait planter le noyau de l’invité pendant notre test. Intel VT-x, EPT et unrestricted guest sont requis.

## Origine et périmètre

Ce travail est parti du code bhyve imbriqué publié par Marietto2008. Le dépôt lié [bhyve-nested-strumenti](https://github.com/Marietto2008/bhyve-nested-strumenti) contient surtout les outils de reproduction et la documentation ; ses notes de provenance désignent la branche complémentaire [`freebsd-src` `vmm-nested-16`](https://github.com/Marietto2008/freebsd-src/tree/vmm-nested-16), au commit [`ec105b0`](https://github.com/Marietto2008/freebsd-src/commit/ec105b041f7283b7a015c48b3ec9495bf7ec6b83), comme référence du code noyau et de bhyve.

Cette source visait un instantané de développement de FreeBSD `main` avec `__FreeBSD_version` 1600028, appelé 16-CURRENT. Ce n’était pas une version officielle FreeBSD 16.0. Le projet d’origine couvrait aussi Windows, Hyper-V, WSL2, les invités Linux et un accélérateur QEMU. Ce dépôt a retiré ces objectifs et adapté le code à FreeBSD 15.1-RELEASE, la [version de production la plus récente](https://www.freebsd.org/releases/) au 2026-12-03. Son périmètre se limite à FreeBSD et bhyve : un hôte FreeBSD et des invités FreeBSD imbriqués. Il ne contient pas l’accélérateur QEMU ni les chemins Windows, Linux ou WSL2.

### Modifications pour compiler avec la 15.1

L'arborescence était le `vmm`/bhyve de la 15.1 avec des modifications, dont certaines utilisaient des interfaces présentes seulement dans des FreeBSD plus récents. Elles ont été corrigées :

- `ppt.c` appelait `pcie_flr_supported()`, absente de la 15.1. Il vérifie maintenant lui-même le bit de capacité FLR PCIe.
- `vmx_nested.c` utilisait `UINT_MAX` sans `<sys/limits.h>`, qu'une compilation du noyau 15.1 n'inclut pas implicitement.
- `vmm.c` et `vmx.c` appelaient `lapic_ipi_alloc()` avec deux arguments. La 15.1 a la forme à un argument.
- `vtd.c`, `amdvi_hw.c` et `ivrs_drv.c` affectaient `PHYS_TO_DMAP()` à des pointeurs sans conversion. Dans la 15.1 elle renvoie un `vm_offset_t`.
- `share/mk/src.libnames.mk` traitait `lib9p` comme une bibliothèque privée (`-lprivate9p`). La 15.1 l'installe sous le nom `lib9p`.
- bhyve prend maintenant ACPICA et `x86/include/apicreg.h` dans le `SYSDIR` de l'hôte, après les en-têtes de cette arborescence. `build.sh` transmet `SYSDIR`.
- bhyve et bhyvectl incluent maintenant le `<vmmapi.h>` de cette arborescence, pas celui de l'hôte.
- `pci_virtio_scsi.c` utilisait `strtonumx()` et `__maybe_unused`. Il a maintenant un analyseur local en base 0 et utilise `__unused`.
- L'assistant root appelait `modfind()` sans `<sys/module.h>`.
- `vmx.c` avait perdu `__diagused` sur une variable lue seulement par `KASSERT` : une compilation de release (sans `INVARIANTS`) avec `-Werror` échoue.
- `pci_xhci.c` utilisait `XHCI_HCCPARAMS1`, que le `xhcireg.h` de la 15.1 ne définit pas. L'arborescence le masquait en embarquant des copies plus récentes de `sys/dev/e1000`, `sys/dev/mii` et `sys/dev/usb`. Ces copies ont été retirées ; bhyve lit ces en-têtes dans le `SYSDIR` de l'hôte.

### Correctifs de sécurité repris de la 15.1

Le code embarqué est antérieur à ces commits de la 15.1. Ils sont maintenant dans l'arborescence :

- `efbb1613` (FreeBSD-SA-26:84.vmm) : une écriture par l'invité de bits réservés dans `TSC_AUX` atteignait le MSR de l'hôte. La même valeur pouvait aussi arriver par une liste de chargement de MSR de VM-entry ou de VM-exit de L1 ; voir Sécurité.
- `32b2ee469` : gestion de l'anneau d'événements xHCI (`pci_xhci.c` est maintenant celui de la 15.1).
- `febb02e3` : gestion du redimensionnement du framebuffer (`pci_fbuf.c`, `rfb.c`, `bhyvegc.h` sont maintenant ceux de la 15.1).
- `016433c7` : validation des descripteurs de flux HDA, fusionnée avec la modification de cette arborescence qui transforme en erreurs les assertions déclenchables par l'invité.

### Substituts pour la 15.1

La 15.1 n'a pas certaines interfaces du noyau pour lesquelles ce code `vmm` a été écrit. Le module utilise à la place des substituts locaux :

- Le groupe `vmm` a le gid 978, défini dans le module. La 15.1 n'a pas `GID_VMM`.
- `PRIV_VMM_CREATE` et `PRIV_VMM_DESTROY` valent 711 et 712, définis dans le module. Dans la 15.1, `priv_check` accorde les privilèges inconnus à l'uid 0 et les refuse à tous les autres : créer une VM hors du mode moniteur demande donc root.
- Le nombre de VM par utilisateur est compté dans le module, pas dans `struct uidinfo`.
- Les refus renvoient un simple errno. Il n'y a pas de catégorie d'erreur étendue.

### Retiré

- Le mode accélérateur QEMU : `VM_SET_FLAGS`/`VM_GET_FLAGS`, `VM_RESET_INPLACE`, `VM_LAPIC_SET_STATE`/`GET_STATE`, `VM_LAPIC_CLEAR_IRR`, les chemins `VM_OP_F_*` du noyau et les appels libvmmapi correspondants. bhyve ne les utilisait pas. Voir Sécurité pour la raison.
- Le débogage Windows et Hyper-V : la capture SynIC de Hyper-V (`hw.vmm.vmx.diag_vec`), l'interception du vecteur 30 sur chaque VM et le traçage des injections `hw.vmm.vmx.debug_trace` / `dbg_*`, qui comparait à chaque entrée dans la VM des adresses fixes d'un noyau invité.
- Les sources embarquées d'e1000 (dont un pilote VF pour Hyper-V), de mii et des contrôleurs USB. Aucune n'était compilée.
- La signature d'hyperviseur CPUID est de nouveau `bhyve bhyve `, avec l'extended destination ID au bit 0, comme dans la 15.1. Elle était `KVMKVMKVM`.

Les commentaires qui citent Windows ou Hyper-V décrivent des corrections VMX génériques trouvées avec ce L1. Les chemins de code ne sont pas propres à Windows.

### Problèmes connus

- `vmx_nested.c` et `vmx_vept.c` contiennent encore beaucoup de code de diagnostic (enregistreurs, sondes, amplificateurs de migration forcée), mêlé au chemin des sorties imbriquées. Il est désactivé par défaut et les sysctl qui exposent l'état des invités exigent des privilèges. Le retirer demande des essais sur un hôte FreeBSD.
- Les noms de certains sysctl de diagnostic ont changé avec la traduction des identifiants italiens (par exemple `vept_keep_rientro` devient `vept_keep_reentry`, `vept_vecchia_*` devient `vept_stale_*`). `hw.vmm.vmx.vept_keep`, que l'assistant de chargement règle, n'a pas changé.

## Hôte

- FreeBSD 15.1-RELEASE sur amd64, Intel VT-x avec EPT et unrestricted guest. Le module est compilé avec le `/usr/src` de ce noyau. Une autre version peut échouer à la compilation ou refuser le module.
- Le `/usr/src` du noyau en cours d'exécution, et un répertoire obj du noyau contenant `opt_global.h` : un `buildkernel` terminé, ou un répertoire préparé avec `config -d DIR GENERIC` (comme le fait la CI).
- Un compilateur C. `edk2-bhyve` si l'invité démarre en UEFI.
- Le paquet `polkit` et un agent polkit, pour `load.sh`.
- Une machine qui peut planter sans dommage. Charger ce module remplace `vmm`.
- Le groupe `vmm` avec le gid 978. `install.sh` le crée si ce gid est libre. Les membres de ce groupe peuvent ouvrir `/dev/vmmctl`.

## Compilation

`build.sh` compile dans `stage/` et ne copie rien dans `/boot` ni `/usr`.

```sh
KERNBUILDDIR=/usr/obj/usr/src/amd64.amd64/sys/YOURKERNEL sh build.sh
```

`KERNBUILDDIR` est le répertoire obj du noyau en cours d'exécution. `SYSDIR` vaut par défaut `/usr/src/sys`. `PREFIX` vaut par défaut `/usr/local/nested-vmm`. bhyve est lié avec un rpath `$PREFIX/lib`, et ce chemin est écrit dans `stage/PREFIX`. Changez `PREFIX` avant de compiler, pas après.

Après la compilation, vous pouvez vérifier le résultat sans rien charger :

```sh
sh tests/freebsd/check-stage.sh
```

Le script vérifie que chaque symbole dont le module a besoin est exporté par le noyau en cours d'exécution, que bhyve et bhyvectl trouvent leurs bibliothèques et, en root, que l'assistant refuse les mauvais arguments.

## Installation

En root :

```sh
sh install.sh
```

Cela copie :

| depuis `stage/` | vers |
|---|---|
| `vmm-restore.ko` | `/boot/kernel/vmm-restore.ko` |
| `libexec/nested-vmm-load` | `/usr/local/libexec/nested-vmm-load` |
| `share/polkit-1/actions/org.nestedbhyve.load.policy` | `/usr/local/share/polkit-1/actions/` |
| `bin/bhyve`, `bin/bhyvectl`, `lib/libvmmapi.so*` | le préfixe enregistré dans `stage/PREFIX` |

`install.sh` n'accepte aucun chemin. `sh install.sh --boot` ajoute aussi ces lignes à `/boot/loader.conf`, et s'arrête si l'une des clés a déjà une autre valeur :

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

Ne faites pas exécuter `install.sh` par pkexec. Le script se trouve dans cette arborescence, que le compte qui l'a compilée peut modifier.

## Chargement

Un administrateur lance :

```sh
sh load.sh
```

Cela revient à `pkexec /usr/local/libexec/nested-vmm-load load`. polkit demande une authentification d'administrateur. L'assistant tourne en root et fait deux choses : il charge `vmm-restore` et il règle `hw.vmm.vmx.vept_keep=1`. Il refuse de démarrer si un autre `vmm` est déjà chargé. Il n'accepte ni chemin ni autre sysctl. `load.sh` n'est pas le programme lancé par pkexec.

`hw.vmm.vmx.vept_keep=1` est lu à la création d'une VM imbriquée. Avec `--boot`, le chargeur charge le module au démarrage, et l'étape polkit ne sert que pour charger sans redémarrer.

Si un autre `vmm` est chargé et qu'aucune VM ne tourne, déchargez-le avant `load.sh` :

```sh
kldunload vmm
```

Cette commande se lance en root. L'assistant ne décharge pas de module à votre place.

## Lancer un invité imbriqué

L'utilisateur doit être dans le groupe `vmm`. `-M` est le mode moniteur. Un utilisateur non privilégié ne peut créer une VM que de cette façon, et la VM est détruite quand bhyve se termine. Utilisez le bhyve de cette arborescence, pas `/usr/sbin/bhyve`.

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

`-S` verrouille la mémoire de l'invité externe pour que ses pages physiques restent fixes. La virtualisation imbriquée exige une mémoire verrouillée.

L'image disque et le micrologiciel doivent être lisibles par cet utilisateur. Le chemin du micrologiciel est le fichier habituel de `edk2-bhyve`. Une jail avec `allow.vmm` peut lancer des VM ordinaires. Le VMX imbriqué demande aussi `allow.vmm_nested`.

## Ce qui reste en root

`install.sh` est en root parce qu'il écrit dans `/boot/kernel` et `/usr/local`. `load.sh` est un administrateur qui s'authentifie via polkit. Le processus de l'assistant est root. Le démarrage de l'invité est fait par un utilisateur du groupe `vmm`.

## Sécurité

- `/dev/vmmctl` est en 0660 root:vmm. Le nœud d'une VM est en 0600 et appartient à son créateur. `/dev/pptN` (accès aux BAR depuis l'espace utilisateur) est en 0600 root.
- Le mode QEMU permettait à tout utilisateur capable d'ouvrir le nœud d'une VM de passer une VM en cours d'exécution en mode QEMU avec `VM_SET_FLAGS`. Cet ioctl ne prenait aucun verrou et libérait les minuteries du noyau (vatpit, vhpet, vrtc, vpmtmr) alors que des vCPU et d'autres ioctl pouvaient encore les utiliser ; en retirant ensuite le drapeau, la destruction de la VM appelait `vrtc_cleanup(NULL)`. Ce sont deux plantages du noyau de l'hôte provoqués par un utilisateur du groupe `vmm`. Le mode est retiré.
- Les listes de chargement de MSR de VM-entry et de VM-exit de L1 sont vérifiées avant qu'une valeur n'atteigne un MSR de l'hôte. L'adresse, la taille et le calcul de la plage sont validés, ainsi que les adresses canoniques pour `LSTAR`, `CSTAR` et `KGSBASE`, les bits réservés pour `TSC_AUX` et `SF_MASK`, et les types de mémoire valides pour `PAT`. Une entrée invalide fait échouer l'entrée en VM, comme sur le matériel.
- Les sysctl de diagnostic qui exposent l'état des invités (`hw.vmm.vmx.nested_hcall_*`, `nested_diag_pfrec_dump`, `nested_diag_viol01`, `nested_diag_e0*`, `nested_diag_q48`) exigent des privilèges pour être lus. L'enregistreur d'hypercalls (`hw.vmm.vmx.nested_hcall_reg`) est désactivé par défaut. Avant cette modification, il était actif et lisible par tout utilisateur local.
- Certains diagnostics, une fois activés, écrivent des adresses des invités dans le tampon de messages du noyau. Avec `security.bsd.unprivileged_read_msgbuf=1`, les autres utilisateurs peuvent les lire.
- L'utilisateur qui compile contrôle ce que `install.sh` copie dans `/boot/kernel` : compiler demande donc la même confiance qu'installer. `install.sh` ne suit pas les liens symboliques quand il change les droits.
- `vmx_vept.c` (shadow EPT) est le code le plus risqué : une erreur à cet endroit corrompt la mémoire de l'invité imbriqué. Il n'a jamais été testé par fuzzing.

## Tests et CI

| Script | Où | Quoi |
|---|---|---|
| `tests/lint.sh` | partout | syntaxe shell, shellcheck, politique polkit, règles sur l'assistant et pkexec, substituts 15.1, les correctifs de sécurité ci-dessus, contrôle de privilège sur les sysctl d'état des invités, ni mode QEMU ni pilotes embarqués, pas d'italien dans les commentaires, les chaînes ou les identifiants |
| `tests/syntax-15.1.sh` | Linux ou FreeBSD | `gcc -fsyntax-only` de chaque source avec un checkout de `releng/15.1` (`FREEBSD_SRC=...`, sinon il en clone un) |
| `tests/freebsd/check-stage.sh` | FreeBSD 15.1, après `build.sh` | les symboles du module se résolvent dans le noyau en cours, les bibliothèques sont trouvées, gestion des arguments de l'assistant |

GitHub Actions dans `.github/workflows/` :

- `build.yml` : lint, la vérification de syntaxe 15.1, et `build.sh` + `check-stage.sh` dans une VM FreeBSD 15.1 (`vmactions/freebsd-vm`). Le job dans la VM ne charge pas le module.
- `security.yml` : `tests/lint.sh`, semgrep et flawfinder (rapports SARIF disponibles dans les artefacts téléchargeables du workflow), cppcheck (bloquant sur l'assistant, rapport seulement sur les fichiers du noyau) et une recherche de secrets avec gitleaks. Il tourne aussi chaque semaine.
