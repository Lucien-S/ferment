# Ferment

Contrôleur de chambre de fermentation tempérée, à base d'Arduino Nano V3 (ATmega328P).

Le boîtier (caisse en Sagex isolée) est chauffé par un câble chauffant (17W/m) piloté par un relais, avec un ventilateur pour brasser l'air chaud. Un capteur DS18B20 mesure la température ambiante et un thermostat à hystérésis régule le chauffage pour maintenir une consigne réglable pendant une durée de fermentation donnée (en jours).

## Matériel

- Elegoo Nano V3 (ATmega328P, ancien bootloader)
- Capteur de température DS18B20 (TO-92)
- Relais pour le câble chauffant
- MOSFET IRL8113 pour le ventilateur 12V (brassage d'air)
- Encodeur rotatif (rotation + bouton poussoir)
- Écran LCD 16x2 I2C (QAPASS)

## Câblage

| Broche | Fonction |
|---|---|
| D3 | DS18B20 (DQ), pull-up 4.7kΩ vers 5V obligatoire |
| D8 | Relais chauffage (module actif bas) |
| D4 | Encodeur — bouton (SW) |
| D5 | Encodeur — rotation (CLK) |
| D6 | Encodeur — rotation (DT) |
| D7 | MOSFET ventilateur (Gate, via résistance série + pull-down) |
| A4 | I2C SDA (écran LCD) |
| A5 | I2C SCL (écran LCD) |

## Utilisation

1. **Écran d'accueil** : appui court sur l'encodeur pour commencer.
2. **Durée de fermentation** : saisie en jours, chiffre par chiffre (dizaine puis unité), réglée par rotation et confirmée par appui court.
3. **Température de chauffe** : même principe de saisie à deux chiffres.
4. **Fonctionnement** : le thermostat régule le chauffage, l'écran affiche la température mesurée et le temps restant.
5. **Fin de run** : message de fin, appui court pour relancer une nouvelle saisie.

À tout moment :
- **Appui 5 secondes** : réinitialise le programme (retour à l'écran d'accueil).
- **Appui 10 secondes** : arrêt d'urgence immédiat (coupe le chauffage et le ventilateur).

La progression (jours écoulés, consigne, run en cours) est sauvegardée en EEPROM une fois par jour, pour survivre à une coupure de courant.

## Build

Projet [PlatformIO](https://platformio.org/). Pour compiler et flasher :

```
pio run -t upload
```
