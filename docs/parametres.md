# Paramètres réglables

Inventaire des réglages de la chaîne haptique, en vue d'une petite app
compagnon. Valeurs relevées le 22/11 (fin de la phase 1). « À chaud » :
modifiable sans couper la session ni rebrancher la manette.

```
jeu (Wine) ─► sortie DualSense ─► ds5-usbip ─RTP─► module-rtp-source ─► ds5_dongle_sink ─► dongle ─BT─► manette
  SteamBox      PipeWire           serveur          AIBox (PipeWire)      AIBox             firmware
```

## 1. Serveur ds5-usbip (SteamBox)

| Réglage | Valeur actuelle | Plage / choix | Comment | À chaud |
|---|---|---|---|---|
| **Gain des haptiques** | ×1 (fidèle au jeu) | 0 < g ≤ 64 ; écrêtage doux au-delà de la moitié de la pleine échelle | `--haptics-gain G`, ou fichier `--haptics-gain-file /tmp/ds5-haptics-gain` (un nombre, relu chaque seconde) | **oui** (fichier) |
| Destination RTP | `10.10.10.1:46100` | `IP:PORT` du PC client | `--haptics-to` | non (redémarrage = manette débranchée) |
| Journal détaillé | coupé | marche / arrêt | `-v`, ou signal `SIGUSR1` (bascule) | **oui** (signal) |
| Enregistrement PCM | `/tmp/ds5-audio.raw` | fichier S16_LE 4 canaux 48 kHz | `-d FICHIER` | non |
| Écoute USB/IP | `127.0.0.1:3240` | adresse, port | `-a`, `-p` | non |

Format RTP : L16 big-endian, 48 kHz, type de charge 127, 1 ms (48 trames)
par paquet ; 2 canaux (haptiques 3-4, défaut) ou 4 canaux (haut-parleur 1-2 +
haptiques 3-4 : `--rtp-channels 4`, ou `LIBVIRTUALHID_DUALSENSE_RTP_CHANNELS=4`
pour le Sunshine de sunshine-ds ; le récepteur doit suivre), marquage DSCP EF (`IP_TOS 0xb8`). Le marquage
n'a pas encore été testé seul : il reste à vérifier qu'aucun routeur ne le
pénalise.

**Fichier de réglages et état (backend libvirtualhid, `LIBVIRTUALHID_DUALSENSE_*`)** : `LIBVIRTUALHID_DUALSENSE_SETTINGS=<fichier>` lit des lignes `gain=<float>` (0 < g ≤ 64) et `channels=2|4` ; elles remplacent `…_HAPTICS_GAIN` et `…_RTP_CHANNELS`, et le gain est relu chaque seconde (à chaud). La destination RTP peut venir de l'application hôte (`haptics_destination`), à défaut de `LIBVIRTUALHID_DUALSENSE_HAPTICS_RTP`. `LIBVIRTUALHID_DUALSENSE_STATUS=<fichier>` reçoit chaque seconde un JSON (`attached`, `vhci_port`, `destination`, `channels`, `gain`, `peak_db` par canal, `packets`, `updated_ms`) ; détails dans `libvirtualhid/FACTS.md`, section 9.

**À afficher** : chaque seconde, le serveur journalise le pic et le niveau
RMS des 4 canaux (`audio: 48000 trames | HP G … | haptique G … (N non nuls)`) ;
état de la session (`périphérique importé`, `session terminée`) ; état de
la recopie (`miroir : …`).

## 2. PipeWire de SteamBox

| Réglage | Valeur attendue | Pourquoi | Comment | À chaud |
|---|---|---|---|---|
| **Volume de la sortie DualSense** | **100 %** | À 40 % (défaut), PipeWire atténuait les haptiques de 24 dB ; une vraie DualSense n'applique ce volume qu'au haut-parleur | `pactl set-sink-volume <sortie DualSense> 100%` (mémorisé par WirePlumber) | oui |
| **Sortie du flux haptique du jeu** | sortie DualSense | Si la manette est rebranchée pendant que le jeu tourne, le flux 4 canaux (« PipeWire ALSA [wine64-preloader] ») reste sur la sortie par défaut : haptiques dans le son du jeu | `pactl move-sink-input <flux> <sortie DualSense>` ; mieux : brancher la manette avant le jeu | oui |
| Sortie par défaut | celle de Sunshine | Hors session, la sortie DualSense devient celle par défaut | à fixer par règle WirePlumber (priorité basse), à faire | — |

## 3. Client (`ds5-usbip-client`, PC Moonlight)

Depuis le 29/11, le client universel remplace le récepteur PipeWire fait à
la main. Réglages dans `~/.config/ds5-usbip-client.conf`, tous **à chaud**
(menu du tray ou fichier) :

| Clé | Défaut | Plage | Effet |
|---|---|---|---|
| `latency_ms` | 20 | 5 – 200 | cible du tampon de gigue, sans coupure |
| `haptics_gain` | 1 | 0,25 – 4 | canaux 3-4, écrêtage doux comme le gain du serveur |
| `speaker_volume` | 100 | 0 – 100 % | canaux 1-2 (haut-parleur de la manette) |
| `paused` | 0 | 0 / 1 | libère la manette |
| `port`, `backend` | 46100, auto | — | au démarrage seulement |

Plus de réglage du nombre de canaux, de `audio.position` ni du nom de sortie :
déduits des paquets et de l'identifiant USB. La règle des blocs de 128 reste
utile en mode PipeWire (`install --latency-rule`).

### Client Moonlight (`ds5-low-latency`, voie Moonlight)

Paramètres > Entrées et manettes > « DualSense » (visible quand une DualSense
est branchée), appliqués à la session suivante :

| Réglage | Clé (QSettings) | Défaut | Plage | Effet |
|---|---|---|---|---|
| Intensité des haptiques | `dualsensehapticsgain` | 100 | 0 (coupées), 50 – 400 | gain sur les actionneurs, écrêtage doux comme le serveur ; coupées = la vibration classique reste |
| Volume du haut-parleur | `dualsensespeakervolume` | 100 | 0 / 25 / 50 / 75 / 100 | linéaire ; muet = blocs ignorés |
| Force des gâchettes | `dualsensetriggerstrength` | 100 | 0 – 150 | forces de chaque mode d'effet (0x01-0x27) mises à l'échelle et bornées ; 0 = effet « off » |

### Ancienne config d'AIBox (avant le client)

Config portée par le dépôt AIBox depuis le 23/11 : récepteur dans
`/etc/aibox/ds5-usbip-rtp.conf` (chargé par `ds5-usbip.service`), règle de
latence du dongle `52-ds5dongle-latency.conf` (WirePlumber).

| Réglage | Valeur actuelle | Plage / choix | Comment | À chaud |
|---|---|---|---|---|
| **Tampon de réception** (`sess.latency.msec`) | 20 ms | doit dépasser le délai de la sortie du dongle : 20 ms validé avec le dongle en blocs de 128 (40 ms sans) ; 10 ms : silence | fichier + `systemctl --user restart ds5-usbip.service` (coupe le son de Moonlight : quitter la session avant) ; pour essayer : `pw-cli -m load-module libpipewire-module-rtp-source '{ … }'` sur un autre port | non (fichier) ; oui (pw-cli) |
| Canaux de destination (`audio.position`) | `[ FL FR RL RR ]` | 4 canaux en profil « Direct » du dongle (`[ AUX0 … AUX3 ]` en pro-audio) ; 2 canaux : `[ RL RR ]` | fichier | non |
| Blocs de la sortie du dongle (`api.alsa.period-size`, `node.latency`) | 128 | 128 validé (23/11) ; 256 si craquements ; 512 par défaut | règle WirePlumber + redémarrage de WirePlumber | non |
| Port de réception (`source.port`) | 46100 | doit valoir celui de `--haptics-to` | fichier | non |
| **Volume de la sortie du dongle** (`ds5_dongle_sink`) | **100 %** | à 40 %, -24 dB de plus | `pactl set-sink-volume ds5_dongle_sink 100%` | oui |
| Volume du flux reçu (`ds5_usbip_haptics`) | 100 % | > 100 % = gain logiciel (échelle cubique : 160 % ≈ ×4, 200 % ≈ ×8), écrête | `pactl set-sink-input-volume <flux> N%` | oui |
| Renvoi du son du jeu vers la manette (`ds5-haptics-loopback`) | arrêté | marche = vibration « auto » tirée du son (canaux 1-2) ; en mode « Off », son du jeu dans le haut-parleur de la manette | `systemctl --user stop/start ds5-haptics-loopback` ; redémarre au rebranchement du dongle | oui |

**À afficher** : `pw-link -l` (flux relié à `playback_RL` / `playback_RR`),
`pw-top` (nœud `ds5_usbip_haptics` actif, erreurs), niveau reçu
(`pw-record --target ds5_dongle_sink -P '{ stream.capture.sink=true }'`).

## 4. Firmware du dongle (DS5Dongle-Studio, portail web)

| Réglage | Valeur actuelle | Plage / choix | Effet |
|---|---|---|---|
| **Mode** | Off | Off / Mix / Replace | Off : seules les haptiques natives (canaux 3-4) passent ; Replace : les ignore ; Mix : les mélange à la vibration tirée du son |
| **Haptics Gain** | à vérifier | 1.0 – 2.0 | Multiplie les canaux 3-4 avant la conversion 8 bits (3 kHz) vers le Bluetooth |
| Native Passthrough in Mix (%) | 8 | 0 – 100 | Part des haptiques natives en mode Mix seulement |
| Intensity, Smoothness, Noise Gate, LP Cutoff, Crossover, bandes | 169, 16, 20, 24 Hz, 72 Hz… | — | Vibration « auto » tirée du son (Mix / Replace), sans effet en Off |
| Speaker Effect Leak (volume, filtres…) | 100, … | — | Fuite des effets vers le haut-parleur de la manette |

## 5. Hôte Unraid

| Action | Commande | Remarque |
|---|---|---|
| Brancher la manette émulée | `ds5-usbip-attach attach 127.0.0.1` | après le démarrage de SteamBox, avant le jeu |
| Débrancher | `ds5-usbip-attach detach <port>` | à faire hors des sessions de test |
| État | `ds5-usbip-attach status` | ports vhci-hcd occupés |
| Modules | `modprobe vhci-hcd snd-usb-audio` | à charger à l'amorçage (phase 3) |

## Pour l'app compagnon

Réglages utiles au quotidien, par priorité : gain des haptiques (serveur,
à chaud ; ×1 = niveau d'origine du jeu, comme une vraie DualSense en USB,
au-delà = préférence personnelle), mode et Haptics Gain du dongle, marche/arrêt du renvoi
`ds5-haptics-loopback`, tampon de réception (latence).

**Latence** (décidé le 22/11) : réglée par l'app plutôt que figée. Elle
cumule le trajet réseau (~12 ms vers AIBox) et le tampon de réception
(20 ms depuis le 23/11). L'app peut chercher le minimum en chargeant à chaud un
récepteur d'essai (`pw-cli load-module libpipewire-module-rtp-source`)
avec un tampon décroissant, puis écrire la valeur retenue dans
`/etc/aibox/ds5-usbip-rtp.conf` (application au redémarrage de
`ds5-usbip.service`, hors session Moonlight). En dessous du délai de la sortie du
dongle, le récepteur ne joue que du silence (« Delay to device is higher
than the target buffer size »). Contrôles d'état :
manette branchée, flux haptique du jeu sur la bonne sortie, volumes à
100 % des deux côtés, flux RTP reçu, niveaux par canal. Les réglages
« volume à 100 % » et « sortie du flux » sont des corrections
d'installation plutôt que des préférences : à automatiser (règles
WirePlumber) plutôt qu'à exposer.
