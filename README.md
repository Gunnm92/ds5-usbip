# ds5-usbip

DualSense USB émulée par USB/IP, pour faire passer les **haptiques HD**
(audio, canaux 3-4) des jeux de SteamBox jusqu'à la vraie manette du client
Moonlight.

La DualSense virtuelle de Sunshine (`uhid`) n'a ni carte son ni parent USB :
les jeux ne lui trouvent aucune sortie haptique. Une DualSense émulée comme
un vrai périphérique USB (HID + carte son 4 canaux, branchée par
`vhci-hcd`) règle les deux ; ses canaux haptiques partent ensuite vers le PC
client et le DS5Dongle.

Cible : un backend USB/IP intégré à Sunshine (libvirtualhid, C++), à
partir du code de [vds](https://github.com/hurryman2212/vds) (MIT) ; la
phase 0 est un prototype C++ autonome.

**État (23/11)** : phases 0 à 2 validées. La DualSense USB/IP est créée par
Sunshine à chaque connexion Moonlight ; les haptiques HD et le haut-parleur
partent en RTP vers l'adresse du client (automatique), avec une page
« DualSense » dans l'interface web de Sunshine. Latence côté client ~25 ms.
Reste à faire : [docs/plan.md](docs/plan.md).

## Qui porte quoi

| Dépôt | Rôle |
|---|---|
| **ds5-usbip** (ici) | Bibliothèque USB/IP de la DualSense (`src/usbip/`), outils de mise au point, correctifs qui la posent dans libvirtualhid (`libvirtualhid/`), plan et journal des essais. |
| [sunshine-ds](https://github.com/Gunnm92/sunshine-ds) | Sunshine construit avec ce backend : clone ds5-usbip et lance `libvirtualhid/apply.sh`, ajoute ses propres correctifs Sunshine (destination automatique, page DualSense), règle WirePlumber côté serveur, release. |
| [SteamBox](https://github.com/Gunnm92/SteamBox) | Image du serveur de jeu : installe la release sunshine-ds, accès à vhci-hcd. |
| **ds5-usbip** (`client/`) | `ds5-usbip-client` : client Linux universel, binaire précompilé (réception RTP, sortie sur la manette seulement, tray). |
| AIBox | PC client : installe `ds5-usbip-client` (auparavant : récepteur PipeWire et règles WirePlumber faits à la main). |
| Hôte Unraid | Modules `vhci-hcd` et `snd-usb-audio` au démarrage. |

## Organisation

- `src/usbip/` : **bibliothèque** (namespace `ds5usbip`), copiable telle quelle
  dans un autre projet : protocole USB/IP, modèle de DualSense, session URB,
  helpers vhci-hcd, envoi RTP des haptiques. Aucune sortie console : les
  messages passent par un `LogFn`.
- `src/tools/` : programmes en ligne de commande (serveur TCP, attache, local).
- `libvirtualhid/` : `apply.sh` copie `src/usbip/` dans libvirtualhid et
  applique les correctifs (manette USB/IP, destination, réglages, état).
- `tests/cpp/` : tests C++ de la bibliothèque ; `tests/*.py` : tests Python
  (client USB/IP, mire RTP, relecture d'un enregistrement).

## Client (PC Moonlight, Linux)

`ds5-usbip-client` reçoit le flux RTP et le joue **uniquement** sur la
manette : DS5Dongle ou DualSense (Edge) en USB, trouvée par son identifiant
USB (`054c:0ce6`, `054c:0df2`). Le dongle n'existe en USB que manette allumée :
le client se branche à l'allumage et se détache à l'extinction. Un seul
exécutable x86_64 (glibc ≥ 2.29) ; PipeWire, ALSA et D-Bus sont chargés au
démarrage s'ils sont là.

```sh
curl -L https://github.com/Gunnm92/ds5-usbip/releases/latest/download/ds5-usbip-client-x86_64.tar.gz | tar xz
./ds5-usbip-client install        # service systemd --user + icône ; --latency-rule : blocs de 128 au dongle
ds5-usbip-client doctor           # vérifications (manette, PipeWire, port UDP 46100, tray)
ds5-usbip-client test             # mire de vibration à travers le client
ds5-usbip-client uninstall
```

- Sortie PipeWire (flux lié au dongle, jamais de repli vers une autre sortie)
  ou ALSA direct (`--backend alsa`) ; volume de la manette mis à 100 %.
- Nombre de canaux (2 ou 4) déduit des paquets ; pause de la sortie après 2 s
  sans flux.
- Tray (StatusNotifierItem) : latence, intensité des haptiques, volume du
  haut-parleur, test, pause ; icône verte (flux joué), orange (en attente),
  grise (client arrêté).
- Réglages : `~/.config/ds5-usbip-client.conf` (`latency_ms`, `haptics_gain`,
  `speaker_volume`, `paused`, `port`, `backend`), relus chaque seconde ; état :
  `$XDG_RUNTIME_DIR/ds5-usbip-client.json`.
- Compilation : `client/Dockerfile` (Debian 11) ; release par
  `.github/workflows/client-release.yml` sur un tag `client-v*`. Windows : à
  venir (le cœur RTP / tampon / réglages est portable).

## Compilation

```sh
make                              # build/ds5-usbip-proto, build/ds5-usbip-attach,
                                  # build/ds5-usbip-local (statiques)
build/ds5-usbip-proto --help      # serveur USB/IP sur TCP (SteamBox)
build/ds5-usbip-attach status     # hôte : attache au vhci-hcd (remplace « usbip attach »)
build/ds5-usbip-local --help      # attache locale par socketpair, sans réseau
make test                         # tests C++ de la bibliothèque (build/session_test)
make check-cxx23                  # la bibliothèque compile aussi en C++23
tests/usbip_client_test.py        # test du protocole, serveur lancé (voir l'en-tête)
```

Réglages de la chaîne haptique : [docs/parametres.md](docs/parametres.md).

Code repris de vds et de libvirtualhid (MIT) : voir
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
