# Ovladač Digidesign Mbox pro moderní macOS

**Původní Digidesign Mbox (2002) znovu funkční na Macích s Apple Silicon a aktuálním macOS.**
Zdarma, open source, bez rozšíření jádra a bez zásahů do zabezpečení – stačí poklepat na instalátor.

<p align="center">
  <img src="docs/images/mbox-front-back.jpg" width="640" alt="Digidesign Mbox zepředu a zezadu">
</p>

**Web:** [help.lolek.cz](https://help.lolek.cz) · [English ↑](README.md)

---

Mbox se po instalaci objeví v **Nastavení systému › Zvuk**, v **Nastavení audio MIDI** a v každé
zvukové aplikaci (Logic Pro, Ableton Live, Audacity, Adobe Audition, GarageBand, prohlížeč…).

| | |
|---|---|
| **Podporované zařízení** | Digidesign **Mbox 1. generace** (stříbrnošedý, USB 1.1, USB ID `0dba:1000`) |
| **Nepodporováno** | Mbox 2, Mbox 2 Pro/Mini/Micro, Mbox 3. generace (jiný hardware) |
| **Kanály** | 2 vstupy, 2 výstupy |
| **Formát** | 24 bit, **48 kHz** (jiné vzorkování hardware neumí) |
| **macOS** | 12 Monterey a novější – Apple Silicon i Intel |
| **Vyzkoušeno na** | Mac mini M2 Pro, macOS 27.2.1 |

## Instalace (bez Terminálu)

1. Stáhni **`MboxDriver-x.y.z.pkg`** z [poslední verze](../../releases/latest).
2. Poklepej na něj. Instalátor není podepsaný placeným certifikátem Apple, takže ho macOS
   napoprvé zastaví: otevři **Nastavení systému › Soukromí a zabezpečení**, sjeď dolů a klikni
   na **Přesto otevřít** u hlášky o `MboxDriver…pkg`.
3. Projdi instalátor. Jednou se zeptá na heslo správce a restartuje zvukovou službu macOS
   (zvuk na vteřinu vypadne).
4. Připoj Mbox – rozsvítí se kontrolka **USB**.
5. Vyber **Mbox** v Nastavení systému › Zvuk nebo v aplikaci a nastav aplikaci na **48 kHz**.

Ovladač se spouští automaticky po každém přihlášení a Mbox můžeš kdykoli odpojit a znovu připojit.

## Používání

- **Mikrofon:** kabel **XLR** a *Source* na **mic**. Jack zapojený do stejné kombinované zdířky
  vede do linkového/nástrojového vstupu – dynamický mikrofon přes jack je v režimu *mic* skoro
  neslyšet a ozve se až v *inst*.
- **48V** (phantom) jen pro kondenzátorové mikrofony.
- **Kytara / baskytara:** jack, *Source* **inst**. Klávesy, mixpult: **line**.
- **Mix**: poměr mezi *input* (přímý odposlech bez zpoždění, mimo počítač) a *playback* (zvuk z Macu).
- **Hlasitost:** posuvník hlasitosti v Ovládacím centru a v Nastavení › Zvuk, klávesy hlasitosti
  i ztlumení s Mboxem fungují (od verze 1.1.0). Úroveň se nastavuje softwarově a pamatuje se
  i po restartu; na 100 % zůstane signál beze změny. Knoflíky na předním panelu dál řídí
  analogové úrovně jako dřív.
- **Inserts** nech prázdné, pokud nepoužíváš insertový kabel – cokoli zapojeného přeruší signál.

## Odinstalace

**Aplikace › Utility › Uninstall Mbox Driver** a potvrdit.

## Jak to funguje

Doplněk Core Audio (`Mbox.driver`) zveřejní Mbox jako běžné zvukové zařízení a se službou na
pozadí (`mboxd`) si vyměňuje zvuk přes sdílenou paměť. `mboxd` obsluhuje USB (libusb), běží
s realtime prioritou a přesně dorovnává rozdíl mezi krystalem Mboxu a hodinami Macu
kvalitním převzorkováním (64bodový sinc), takže nevznikají lupnutí ani výpadky. Podrobnosti,
výsledky simulací a návod na sestavení ze zdrojových kódů jsou v [anglickém README](README.md).

## Problémy

- **Mbox není v aplikaci vidět:** zavři a znovu otevři aplikaci, zkontroluj kontrolku USB
  a log `~/Library/Logs/mboxd.log` (má tam být `Mbox connected, streaming…`).
- **Ticho z mikrofonu:** kabel XLR, *Source: mic*, vytočit *Gain*.
- **Lupání:** založ prosím issue a přilož `~/Library/Logs/mboxd.log`.

## Licence

[MIT](LICENSE). Digidesign, Mbox, Pro Tools a Avid jsou ochranné známky společnosti Avid
Technology, Inc. Nezávislý projekt, s firmou Avid nijak nesouvisí. Používáš na vlastní riziko.
