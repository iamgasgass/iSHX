<div align="center">

<img src="assets/ishx-icon.png" alt="iSHX" width="128" height="128" />

# iSHX

**Un agente AI e una vera shell Linux sull'iPhone, che sa installare [iLoader X](https://github.com/iamgasgass/iLoaderX) senza computer.**

[![Build](https://github.com/iamgasgass/iSHX/actions/workflows/ios.yml/badge.svg)](https://github.com/iamgasgass/iSHX/actions/workflows/ios.yml)
[![Release](https://img.shields.io/github/v/release/iamgasgass/iSHX?include_prereleases&style=flat&color=3686EE)](https://github.com/iamgasgass/iSHX/releases)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-3686EE.svg)](LICENSE)
![iOS](https://img.shields.io/badge/iOS-16%2B-3686EE)

[Sito](https://iamgasgass.github.io/iSHX/) · [Scarica](#installare-ishx) · [Installare iLoader X](#installare-iloader-x) · [iLoader X for rootshell](#metodo-c--iloader-x-for-rootshell) · [Novità rispetto a Open Minis](#cosa-cè-in-più) · [Compilare](#compilare)

</div>

---

iSHX è un fork di [Open Minis](https://github.com/OpenMinis/OpenMinis) (GPLv3) con un
nome, un'icona e un'interfaccia propri. Fa tutto quello che fa Open Minis (modelli
Claude, GPT, Gemini e altri, una shell Alpine Linux sul dispositivo, skill, memoria,
integrazione con il sistema) e riunisce in **una sola app** ciò per cui prima servivano
rootshell e Open Minis: abbinare l'iPhone con se stesso e installare iLoader X.

## Cosa c'è in più

| | |
|---|---|
| **Liquid Glass** | Interfaccia nativa iOS 26: barre e fogli di sistema, più ogni superficie disegnata a mano (pulsanti flottanti, popup, tasti del terminale) in vetro, nel colore accento dell'app. Su iOS 16–25 resta il materiale classico. |
| **`minis-bonjour`** | Bonjour per la shell, secondo la specifica [`bonjour.md`](src/shared/cli/bonjour.md): cercare, pubblicare e raggiungere servizi. È ciò che permette a siboot di comparire in *Impostazioni › Modalità sviluppatore › Pair with siboot*. |
| **Programmi `.wasm` come in rootshell** | `./programma.wasm` gira con un runtime WASI compatibile con l'ABI di rootshell (`rootshell_socket_*`, `rootshell_terminal_*`). Connessioni TLS di sistema, ricerche Bonjour, annunci mDNS come servizi dell'app, OSC 777 notifiche iOS, OSC 52 appunti, OSC 1337 link in Safari. Basta per [iLoader X for rootshell](https://github.com/iamgasgass/iLoaderX/tree/main/rootshell). |
| **`ifconfig`** | Interfacce e indirizzi nel formato BSD di macOS e rootshell. |
| **Account Apple gratuito** | `iSHX.ipa` chiede solo l'App Group e non ha estensioni: un solo App ID. iCloud si disattiva da sé se la firma non lo concede, invece di far chiudere l'app. |
| **Il suo nome ovunque** | Icona, prompt `root@ishx`, `hostname`, schema `ishx://`. I comandi `minis-*`/`apple-*` e i percorsi `/var/minis` restano uguali, così script e skill per Open Minis funzionano così come sono. |

<p align="center"><img src="assets/ishx-icons.png" alt="Le icone di iSHX: chiara, scura, Legacy chiara, Legacy scura, colorata" width="640" /></p>

## Installare iSHX

iSHX non è sull'App Store: si installa una volta con un sideloader (SideStore, AltStore,
Sideloadly, LiveContainer, TrollStore…).

| File | Per | Contiene |
|---|---|---|
| [**iSHX.ipa**](https://github.com/iamgasgass/iSHX/releases/download/nightly/iSHX.ipa) | account Apple **gratuito** | l'app, senza estensioni né iCloud |
| [**iSHX-Full.ipa**](https://github.com/iamgasgass/iSHX/releases/download/nightly/iSHX-Full.ipa) | account sviluppatore **a pagamento** | anche condivisione, app File, Live Activity, iCloud, HealthKit, HomeKit, NFC, WeatherKit |

Le IPA vengono compilate da [GitHub Actions](https://github.com/iamgasgass/iSHX/actions) a ogni push su `main`.
Con SideStore o AltStore puoi aggiungere la sorgente `https://iamgasgass.github.io/iSHX/ishx.json`:
ogni nuova build arriva come aggiornamento. Tutti i passaggi sono anche sul
[sito di installazione](https://iamgasgass.github.io/iSHX/install.html).

## Installare iLoader X

Servono **iOS 27**, **Wi‑Fi**, **Modalità sviluppatore** attiva e
[LocalDevVPN](https://apps.apple.com/app/id6755608044) (App Store).
Il terminale si apre da **Open Shell Terminal** sotto “Welcome to iSHX”, o dall'icona della console in alto a destra › **Shell Terminal**.

### Metodo A · solo siboot (il più semplice)

Collega LocalDevVPN ed esegui:

```sh
wget -qO- https://raw.githubusercontent.com/FrizzleM/siboot/main/minis/install.sh | sh -s -- --ipa https://github.com/iamgasgass/iLoaderX/releases/latest/download/iLoaderX.ipa
```

Quando siboot lo chiede: *Impostazioni › Privacy e sicurezza › Modalità sviluppatore*,
in fondo **Pair with siboot**, codice del telefono e codice a 6 cifre; poi, in iSHX,
email, password e codice dell'account Apple.

### Metodo B · gli stessi comandi di rootshell

Una riga alla volta:

```sh
curl -fsSLO https://raw.githubusercontent.com/FrizzleM/siboot/main/rootshell/bin/siboot-pair.wasm
ifconfig en0 > ifconfig.txt
./siboot-pair.wasm
```

Il `curl` risponde 404 (il file è stato tolto da siboot il 26/11/2026): non importa,
iSHX ne contiene una copia e `./siboot-pair.wasm` parte lo stesso. La prima volta
consenti l'accesso alla **rete locale**. Poi **Pair with siboot** nelle Impostazioni
(il codice arriva anche come notifica); non serve "Location Diary": iSHX si tiene attiva
da sola. Alla fine iSHX stampa il passo successivo, con LocalDevVPN collegata:

```sh
wget -qO- https://raw.githubusercontent.com/FrizzleM/siboot/main/minis/install.sh | sh -s -- --pairing-file "$PWD/rp_pairing_file.plist" --ipa https://github.com/iamgasgass/iLoaderX/releases/latest/download/iLoaderX.ipa
```

### Metodo C · iLoader X for rootshell

La stessa riga che si usa in rootshell:

```sh
sh -c "$(curl -fsSL https://iamgasgass.github.io/iLoaderX/install.sh)"
```

Mette `iloaderx.wasm` in `~/bin` e la funzione `iloaderx` in `~/.rootshellrc`, che iSHX
carica in ogni nuova shell: le volte successive basta scrivere `iloaderx`. In iSHX
`curl` c'è anche senza `apk add curl` (un piccolo adattatore su `wget`), i link che
iLoader X apre vanno in Safari e le sue connessioni HTTPS e ricerche Bonjour
(`_remotepairing._tcp`) passano da iOS, come in rootshell.

## Compilare

Come Open Minis: guida completa in [BUILDING.md](BUILDING.md). Le patch di iSHX al
kernel iSH sono in [`deps/patches/ish`](deps/patches/ish) e `deps/build_ish.sh` le
applica da solo. Il workflow [`ios.yml`](.github/workflows/ios.yml) fa tutto su un runner
macOS (dipendenze, app, due IPA). I test del runtime WASM girano anche su Linux:

```sh
CC=clang src/ios/ISHX-Tests/rsw/run.sh
```

### Dove sta il codice di iSHX

```
src/ios/ISHX/Bonjour/PeerBridge.swift   minis-bonjour (Network.framework)
src/ios/ISHX/WASM/                      runtime WASM compatibile rootshell + wasm3
src/ios/ISHX/ISHXOffloads.m             ifconfig, *.wasm, registrazione dei comandi
src/ios/ISHX/ISHXGlass.swift            Liquid Glass con ripiego per iOS 16–25
src/ios/ISHX/ISHXKeepAlive.swift        resta attiva mentre abbini nelle Impostazioni
src/ios/Shared/SharedContainerStore.swift   App Group reale della firma, iCloud solo se concesso
deps/patches/ish/                       tabella degli offload a 64, "*.wasm", ifconfig
```

## Crediti e licenza

iSHX è distribuita con licenza **GPLv3**, come Open Minis da cui deriva. Grazie a
[Open Minis](https://github.com/OpenMinis/OpenMinis), [iSH](https://github.com/ish-app/ish),
[wasm3](https://github.com/wasm3/wasm3) (MIT), [siboot](https://github.com/FrizzleM/siboot)
di FrizzleM (MIT) e all'ABI WASM documentata da [rootshell](https://github.com/kitknox/rootshell) (MIT).
Elenco completo in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

iSHX non è affiliata a Open Minis, rootshell, siboot, SideInstaller o Apple.
