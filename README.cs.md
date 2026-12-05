# Ovladač Digidesign Mbox pro moderní macOS

**Tvůj starý Digidesign Mbox zase funguje – na Macích s Apple Silicon i v nejnovějším macOS.**
Zdarma a open source. Stáhni, poklepej, připoj, hraj.

<p align="center">
  <img src="docs/images/mbox-front-back.jpg" width="640" alt="Digidesign Mbox zepředu a zezadu">
</p>

**Web:** [help.lolek.cz](https://help.lolek.cz) · **[Stáhnout poslední verzi](../../releases/latest)** · [English ↑](README.md)

---

První Digidesign Mbox (2002) na Macu přestal fungovat už před mnoha lety. Tento ovladač ho vrací
do hry: po instalaci se Mbox chová jako každá jiná zvuková karta – najdeš ho v
**Nastavení systému › Zvuk**, v Nastavení audio MIDI a v každé zvukové aplikaci (Logic Pro,
GarageBand, Ableton Live, Audacity, Adobe Audition, Hudba, prohlížeč…).

## Co umí

- 🎙 **Nahrávání i přehrávání** – 2 vstupy a 2 výstupy v kvalitě 24 bit / 48 kHz.
- 🔊 **Hlasitost z Macu** – funguje posuvník hlasitosti, klávesy hlasitosti i ztlumení.
- ✨ **Čistý zvuk** – bez lupání a výpadků, i po hodinách přehrávání.
- 🔌 **Prostě funguje** – spouští se sám, zvládne odpojení, uspání i probuzení Macu.
- 🍏 **Každý moderní Mac** – Apple Silicon i Intel, macOS 12 Monterey a novější.
- 🛡 **Bezpečný** – žádná rozšíření jádra, žádné zásahy do zabezpečení Macu.

| | |
|---|---|
| **Funguje s** | Digidesign **Mbox 1. generace** (stříbrnošedý, USB 1.1) |
| **Nefunguje s** | Mbox 2, Mbox 2 Pro/Mini/Micro, Mbox 3. generace (jiný hardware) |
| **Vyzkoušeno na** | Mac mini M2 Pro, macOS 27.2.1 |

## Co je nového

**1.2.0** – prosinec 2026
- Čisté uspání a probuzení: před spánkem Macu ovladač Mbox uvolní, po probuzení se k němu sám
  znovu připojí.
- Opravena drobnost, která se na pozadí hromadila, když nic nehrálo.

**1.1.0** – prosinec 2026
- Posuvník hlasitosti, klávesy hlasitosti a ztlumení teď ovládají Mbox (dřív byl posuvník
  zašedlý). Nastavená hlasitost vydrží i restart.

**1.0.0** – prosinec 2026
- První verze: Mbox funguje na moderních Macích – nahrávání, přehrávání i obojí najednou,
  v každé aplikaci, s jednoduchým instalátorem.

Všechny verze ke stažení jsou na stránce [Releases](../../releases).

## Instalace (bez Terminálu)

1. Stáhni **`MboxDriver-x.y.z.pkg`** z [poslední verze](../../releases/latest).
2. Poklepej na něj. Instalátor není podepsaný placeným certifikátem Apple, takže ho macOS
   napoprvé zastaví: otevři **Nastavení systému › Soukromí a zabezpečení**, sjeď dolů a klikni
   na **Přesto otevřít** u hlášky o `MboxDriver…pkg`.
3. Projdi instalátor. Jednou se zeptá na heslo, zvuk Macu na vteřinu vypadne.
4. Připoj Mbox – rozsvítí se kontrolka **USB**.
5. Vyber **Mbox** v Nastavení systému › Zvuk nebo v aplikaci a nastav aplikaci na **48 kHz**.

Aktualizace na novější verzi probíhá stejně – stačí nainstalovat nový balíček.

## Používání

- **Mikrofon:** kabel **XLR** a *Source* na **mic**. Jack zapojený do stejné kombinované zdířky
  vede do linkového/nástrojového vstupu – dynamický mikrofon přes jack je v režimu *mic* skoro
  neslyšet a ozve se až v *inst*.
- **48V** (phantom) jen pro kondenzátorové mikrofony.
- **Kytara / baskytara:** jack, *Source* **inst**. Klávesy, mixpult: **line**.
- **Mix**: poměr mezi *input* (přímý odposlech bez zpoždění, mimo počítač) a *playback* (zvuk z Macu).
- **Hlasitost:** posuvník hlasitosti, klávesy hlasitosti i ztlumení na Macu s Mboxem fungují.
  Knoflíky na předním panelu fungují jako dřív.
- **Inserts** nech prázdné, pokud nepoužíváš insertový kabel – cokoli zapojeného přeruší signál.

## Odinstalace

**Aplikace › Utility › Uninstall Mbox Driver** a potvrdit.

## Problémy

- **Mbox není v aplikaci vidět:** zavři a znovu otevři aplikaci, zkontroluj kontrolku USB
  a log `~/Library/Logs/mboxd.log` (má tam být `Mbox connected, streaming…`).
- **Ticho z mikrofonu:** kabel XLR, *Source: mic*, vytočit *Gain*.
- **Lupání:** založ prosím issue a přilož `~/Library/Logs/mboxd.log`.

<details>
<summary><b>Pro vývojáře: jak to funguje</b></summary>

Doplněk Core Audio (`Mbox.driver`) zveřejní Mbox jako běžné zvukové zařízení a se službou na
pozadí (`mboxd`) si vyměňuje zvuk přes sdílenou paměť. `mboxd` obsluhuje USB (libusb), běží
s realtime prioritou a přesně dorovnává rozdíl mezi krystalem Mboxu a hodinami Macu
kvalitním převzorkováním (64bodový sinc), takže nevznikají lupnutí ani výpadky. Podrobnosti,
výsledky simulací a návod na sestavení ze zdrojových kódů jsou v [anglickém README](README.md).

</details>

## Licence

[MIT](LICENSE). Digidesign, Mbox, Pro Tools a Avid jsou ochranné známky společnosti Avid
Technology, Inc. Nezávislý projekt, s firmou Avid nijak nesouvisí. Používáš na vlastní riziko.
