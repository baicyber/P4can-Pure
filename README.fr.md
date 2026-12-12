# P4can-Pure

**[中文](README.md) · [English](README.en.md)**

**Branche priorité stabilité · à partir de `v3.29.3-P4can-Pure1`**

> Après avoir corrigé une petite chose, voici une version qui ne demande qu'une seule chose : **rester stable, ne jamais redémarrer.**

L'interface est en chinois par défaut ; passez en anglais via le bouton en haut à droite.

> [!IMPORTANT]
> Ce dépôt ne publie **que les firmwares compilés (.bin) via GitHub Releases — le code source n'est pas ouvert.** Le source reste chez l'auteur, en local/privé.

---

## Dernière mise à jour (v3.29.3-P4can-Pure1)

Téléchargez la dernière version sur la [page Releases](https://github.com/baicyber/P4can-Pure/releases/latest).

Construite sur la base légère et stable `v3.29.3-alight-shift-gpio-rebootfix`, avec toutes les
fonctionnalités importées de `P4can-No-Reboot v3.29.3-exp5` — pas seulement pour empiler des
fonctions, mais avec un objectif central : **aucun redémarrage (renforcé)**.

**Tout est conservé :**

- **Éclairage** : module exp5 `lighting/` (feu de route AP, strobe, brouillard arrière, frein dynamique), dont la logique de feu de route manuel AP corrigée ; les anciens `feifan_lighting.h`/`feifan_strobe.h` entièrement supprimés.
- **Changement de rapport auto** : `automatic_shift/` le plus récent de exp5 (dont v12 live decision).
- **Interface** : panneau exp5 complet, avec une **température de la puce de la carte** en haut à droite (pas la batterie).
- **Bluetooth / APP iOS** : Bluetooth activé par défaut, avec le canal BLE et le chiffrement/mot de passe requis par l'APP iOS. L'iPhone se connecte en Bluetooth — ni Wi-Fi ni passerelle F50 nécessaires.
- **Wi-Fi** : toutes les fonctions Wi-Fi de exp5 (relais AP/STA, entrée de config) pour le contrôle par APP.
- **Summon à distance illimitée** : position voiture 0x309 → position téléphone 0x3DB + battement 10 Hz.
- **Interrupteur fusionné** : Véhicule banni + Restauration TLSSC en un seul Toggle.
- **Broches** : configuration d'origine conservée (BODY 20/21, CHASSIS 22/23, PARTY 26/27).

---

## Comment elle évite les redémarrages

### Mécanismes anti-redémarrage hérités (code inchangé)

Nouvelle tentative de CAN sur place, dégradation gracieuse au lieu d'un redémarrage complet,
suppression de priorité TWDT, séparation des tâches par cœur, auto-réparation BLE,
récupération BusOff persistante, tampon circulaire d'historique de reset.

### Nouveau : disjoncteur de redémarrages rapides

> Cible un mode de défaillance réel et non couvert : **crash quelques secondes après le boot → reboot → crash à nouveau.**

- Utilise les compteurs RTC existants : 4 démarrages consécutifs qui n'ont pas tenu 20 s ;
- une fois déclenché, ce cycle **ignore le CAN et ne garde que Web / OTA / config**, pour pouvoir encore se connecter et récupérer — ce qui brise la boucle ;
- un seul cycle dépassant 20 s **réinitialise automatiquement** le disjoncteur — aucun impact en fonctionnement normal.

Voir [CHANGELOG-PURE.md](CHANGELOG-PURE.md).

---

## Téléchargement

Dernière version (recommandée) : [page Releases](https://github.com/baicyber/P4can-Pure/releases/latest)

- `...-ota.bin` — mise à jour OTA web / APP.
- `...-full.bin` — image complète (premier flash / débriquage).

Mise à jour : le téléphone se connecte au hotspot P4 → Réglages → Mise à jour firmware → choisir le paquet → confirmer deux fois.

> [!WARNING]
> **Réservé à Waveshare ESP32-P4-C6** (non compatibles entre versions ; portez vous-même pour autre matériel).
>
> **Les versions 32M et 16M ont des tables de partitions incompatibles** — un mauvais flash n'initialise même pas le bootloader ; récupération USB uniquement. Vérifiez votre version avant de flasher.

---

## Remerciements

**Source amont** [P4can-universal-unlock](https://github.com/06066060606060/P4can-universal-unlock)
· Référence fonctionnelle [P4can-No-Reboot](https://github.com/baicyber/P4can-No-Reboot)

---

## Sécurité et conformité

Cet outil est destiné au **réglage sur circuit fermé**. Modifier le comportement du véhicule
(strobes, suppression du mode sans perturbation, suppression du monitoring conducteur, etc.)
peut être illégal sur la voie publique et rendre le véhicule non conforme à l'homologation.

- À utiliser sous votre seule responsabilité ; l'auteur décline toute responsabilité
- N'utilisez pas sur la voie publique les fonctions affectant feux, klaxon ou limitation de vitesse
- Avant de flasher, assurez-vous de pouvoir débriquer (image complète + câble USB)

Aucun lien avec Tesla. Tesla, Model 3/Y et autres marques appartiennent à leurs propriétaires.
Droits et conditions de la base : [NOTICE](NOTICE) ; ajouts de ce projet : [LICENSE](LICENSE).

---

## ☕ Sponsor

> Le firmware est gratuit. S'il vous a fait gagner du temps, offrez un café à l'auteur.

<table>
  <tr>
    <td align="center"><img src="docs/sponsor/web_alipay.jpg" width="220" alt="QR code Alipay"><br><sub><b>Alipay</b></sub></td>
    <td align="center"><img src="docs/sponsor/wechat_reward_qr.jpg" width="220" alt="QR code WeChat Reward"><br><sub><b>Récompense WeChat</b></sub></td>
  </tr>
</table>

## 📮 Contact

> Retours et autres projets.

<table>
  <tr>
    <td align="center"><img src="docs/sponsor/web_douyin.jpg" width="220" alt="QR code Douyin"><br><sub><b>Douyin · @耶基大学懂事长</b><br>ID <code>yejiuni</code></sub></td>
    <td align="center"><img src="docs/sponsor/web_wechatauthor.jpg" width="220" alt="QR code WeChat de l'auteur"><br><sub><b>WeChat · scannez pour ajouter</b></sub></td>
  </tr>
</table>

---

[中文](README.md) · [English](README.en.md)
