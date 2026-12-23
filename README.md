# Horloge LED ESP32-C3

Horloge Internet sur quatre matrices MAX7219 (32 x 8), réglable en Bluetooth depuis Chrome sur Android.

- Page de réglage : <https://laboseb.github.io/horloge/> (à ouvrir dans Chrome sur Android)
- Essai sans horloge : <https://laboseb.github.io/horloge/?demo>
- Programme : `firmware/ESP32_C3_Horloge_BLE/` (core esp32 **4.0.0**, partition **Minimal SPIFFS**, bibliothèques MD_Parola et MD_MAX72XX).
- Mise à jour sans câble : définir un mot de passe dans la page, puis envoyer le programme depuis l'IDE Arduino vers le port réseau `Horloge-XXXX` (guide, chapitre 6).

Guide complet : [docs/Guide_Horloge_LED_ESP32-C3_Bluetooth.pdf](docs/Guide_Horloge_LED_ESP32-C3_Bluetooth.pdf)

Aucun identifiant n'est contenu dans ce dépôt : le WiFi est saisi depuis le téléphone et conservé dans l'horloge.

Données météo : [Open-Meteo](https://open-meteo.com/) (CC BY 4.0). Couleurs Tempo : [calendrier-tempo.fr](https://www.calendrier-tempo.fr/) (CC BY 4.0).
