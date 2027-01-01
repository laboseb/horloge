# Horloge LED ESP32-C3

Horloge Internet sur quatre matrices MAX7219 (32 x 8), réglable en Bluetooth depuis Chrome sur Android.

Affiche l'heure et, en alternance, la date, la température, la pluie, le vent, la pression QNH, les prévisions de demain, le soleil, la qualité de l'air et la couleur EDF Tempo.

- Page de réglage : <https://laboseb.github.io/horloge/> (à ouvrir dans Chrome sur Android)
- Essai sans horloge : <https://laboseb.github.io/horloge/?demo>
- Programme : `firmware/ESP32_C3_Horloge_BLE/` (core esp32 **4.0.0**, partition **Minimal SPIFFS**, bibliothèques MD_Parola et MD_MAX72XX).
- Mise à jour sans câble : définir un mot de passe dans la page, puis envoyer le programme depuis l'IDE Arduino vers le port réseau `Horloge-XXXX` (guide, chapitre 6).

Guide complet : [docs/Guide_Horloge_LED_ESP32-C3_Bluetooth.pdf](docs/Guide_Horloge_LED_ESP32-C3_Bluetooth.pdf)

Aucun identifiant n'est contenu dans ce dépôt : le WiFi est saisi depuis le téléphone et conservé dans l'horloge.

## Version 24

- Ordre de passage au choix : l'heure, puis la date, puis les autres informations comme vous voulez.

Reprises de la version 23 :

- Vent (km/h ou nœuds, rafales en option) et pression QNH (valeur de modèle, à ne pas utiliser pour voler).
- Alternance réglable en secondes, avec deux informations favorites au maximum.
- Textes courts et fixes, ou complets et défilants ; heure seule la nuit.
- Source météo au choix (Météo-France, Open-Meteo, MET Norway), avec secours automatique.
- Double clignotement de la première colonne à chaque enregistrement, et cause affichée si la météo manque.

Depuis la version 22 ou 23 : téléverser la 24 par-dessus, les réglages sont conservés.

Données météo : [Open-Meteo](https://open-meteo.com/) (CC BY 4.0), dont les modèles de Météo-France, et [MET Norway](https://www.met.no/) (CC BY 4.0). Couleurs Tempo : [calendrier-tempo.fr](https://www.calendrier-tempo.fr/) (CC BY 4.0).
