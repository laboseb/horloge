// ============================================================================
//  ESP32-C3 - HORLOGE NTP / DATE / METEO - reglages par Bluetooth (BLE)
//  Afficheur 4 matrices MAX7219 FC16 (32 x 8)
//
//  Version 22 - 23/12/2026
//
//  Cablage : CLK=GPIO4  DIN=GPIO6  CS=GPIO7  VCC=5V  GND=GND
//
//  IDE Arduino :
//    Carte            : ESP32C3 Dev Module
//    Core             : esp32 by Espressif 4.0.0 (OBLIGATOIRE : BLE reecrit)
//    USB CDC On Boot  : Enabled
//    Partition Scheme : Minimal SPIFFS (1.9MB APP with OTA/128KB SPIFFS)
//  Bibliotheques      : MD_Parola, MD_MAX72XX (MajicDesigns)
//
//  AUCUN identifiant WiFi dans ce fichier : il est saisi depuis le telephone,
//  puis conserve dans la memoire flash (NVS). Ce fichier peut etre publie.
// ============================================================================
//
//  COMMENT LE PROGRAMME EST ORGANISE
//  ---------------------------------
//  Trois activites tournent en parallele :
//    1. loop()          : affichage, luminosite, reglages recus, mise a jour WiFi.
//                         C'est la SEULE a dessiner sur les matrices.
//    2. tacheReseau()   : WiFi, heure NTP, meteo, EDF Tempo. Elle peut attendre
//                         plusieurs secondes sans figer l'affichage.
//    3. tache Bluetooth : fournie par le core. Elle depose les messages du
//                         telephone dans une file, que loop() traite ensuite.
//
//  Deroulement de l'affichage (enum Etat) :
//    INTRO -> ATTENTE ("WiFi ??" ou "--:--") -> NTPOK -> HEURE <-> INFO
//    CODE s'intercale quand un telephone demande l'appairage.
//
//  POUR PERSONNALISER
//    Texte d'accueil      : setup(), defiler("LaboSeb Sync. WIFI")
//    Reglages d'usine     : struct Reglages
//    Fuseau, serveurs NTP : FUSEAU, NTP1, NTP2
//    Textes des infos     : texteInfo()
//    Dessin des chiffres  : test_sba_Fonts_Data.h (1 octet par colonne, bit 0 = haut)
//
//  MISE A JOUR PAR WIFI (OTA) : voir gererOta(), et le chapitre 6 du guide PDF.
// ============================================================================
#include <WiFi.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <BLE.h>
#include <SPI.h>
#include <MD_Parola.h>
#include <MD_MAX72xx.h>
#include <esp_timer.h>
#include <time.h>
#include <atomic>
#include "test_sba_Fonts_Data.h"

#define VERSION_PROG 22

// --- Afficheur --------------------------------------------------------------
#define PIN_CLK 4
#define PIN_DIN 6
#define PIN_CS  7
#define NB_MATRICES 4
MD_Parola P(MD_MAX72XX::FC16_HW, PIN_CS, NB_MATRICES);

// --- Heure ------------------------------------------------------------------
const char* FUSEAU = "CET-1CEST,M3.5.0,M10.5.0/3";
const char* NTP1 = "pool.ntp.org";
const char* NTP2 = "time.nist.gov";

// --- Bluetooth : identifiants partages avec la page web ---------------------
#define UUID_SERVICE "7a1c0001-5b0e-4f6d-9a53-8c2f1e6d4b10"
#define UUID_CONFIG  "7a1c0002-5b0e-4f6d-9a53-8c2f1e6d4b10"   // lecture + ecriture
#define UUID_ORDRE   "7a1c0003-5b0e-4f6d-9a53-8c2f1e6d4b10"   // ecriture
#define UUID_ETAT    "7a1c0004-5b0e-4f6d-9a53-8c2f1e6d4b10"   // lecture
#define UUID_RESEAUX "7a1c0005-5b0e-4f6d-9a53-8c2f1e6d4b10"   // lecture

// --- Reglages (valeurs d'usine) ---------------------------------------------
struct Reglages {
  int aube = 330, jour = 420, nuit = 1380;   // minutes : 05h30, 07h00, 23h00
  int iAube = 1, iJour = 2;                  // intensites MAX7219 0..15
  int gNuit = 25;                            // nuit : 0=eteint, 10..100 = % du niveau 0
  int periode = 5;                           // decoupage : 5 ms (200 Hz) ou 10 ms (100 Hz)
  int duree = 30;                            // secondes d'heure fixe
  int vitesse = 40;                          // ms par colonne de defilement
  int infos = 0x07;                          // bit0 date, 1 temp, 2 pluie, 3 demain,
                                             // 4 soleil, 5 air, 6 Tempo
  double lat = 999, lon = 999;               // 999 = commune non choisie
  char ville[33] = "";
  char ota[33] = "";                         // mot de passe de mise a jour WiFi
};
Reglages regl;                               // modifie uniquement par loop()

Preferences prefs;
char nomHorloge[16] = "Horloge";           // complete par la fin de l'adresse MAC : Horloge-A1B2
SemaphoreHandle_t verrou;                    // protege les donnees partagees ci-dessous

// --- Donnees partagees entre loop() et la tache reseau ----------------------
struct Meteo {
  bool ok = false, airOk = false, tempoOk = false;
  uint32_t t = 0, tAir = 0, tTempo = 0;
  int temp = 0, pluie = -1, mini = 0, maxi = 0, air = 0;
  char lever[6] = "", coucher[6] = "", tempo[8] = "";
} meteo;
double pLat = 999, pLon = 999;               // copies pour la tache reseau
int    pInfos = 0;
char   wSsid[33] = "", wPass[65] = "";       // WiFi enregistre
char   wErreur[40] = "";
String txtReseaux;

enum { NET_AUCUN, NET_CONNEXION, NET_OK, NET_ECHEC, NET_SCAN };
std::atomic<int> wEtat{NET_AUCUN};
std::atomic<int> wEssai{0};                    // 0 rien, 1 en cours, 2 reussi, 3 echec
std::atomic<int> nScan{0};
std::atomic<int> wRaison{0};
std::atomic<bool> demandeNtp{false};

// --- Etats de l'affichage (declares ici : l'IDE Arduino l'exige) -------------
enum Etat { INTRO, ATTENTE, NTPOK, HEURE, INFO, CODE };

// --- Files de messages ------------------------------------------------------
#define LG_MSG 481
struct Message { bool config; char txt[LG_MSG]; };
enum { O_SCAN, O_WIFI, O_OUBLI, O_METEO };
struct OrdreNet { int op; char ssid[33]; char pass[65]; };
QueueHandle_t fileMsg, fileNet;

// --- Bluetooth --------------------------------------------------------------
BLEServer bleServeur;
BLECharacteristic cConfig, cOrdre, cEtat, cReseaux;
bool bleOk = false;
std::atomic<int32_t> codeBle{-1};              // code d'appairage a afficher, -1 = aucun
std::atomic<bool> bleConnecte{false}, bleAuth{false};
std::atomic<uint16_t> bleHandle{0};
std::atomic<uint32_t> bleDepuis{0};
std::atomic<int> cfgRes{0};                // 0 rien, 1 enregistre, 2 refuse
std::atomic<int> cfgSeq{0};

// ============================================================================
//  LUMINOSITE
// ============================================================================
esp_timer_handle_t timerPwm = nullptr;
std::atomic<bool> pwmOn{true};
std::atomic<uint32_t> pwmTon{0}, pwmToff{0};
int appInt = -1, appDuty = -1, appPer = -1;  // valeurs appliquees
int      essaiMode = -1;                     // essai : 0 jour, 1 nuit, 3 aube
uint32_t essaiFin = 0;

// Marche/arret des 4 MAX7219 (registre 0x0C), trame SPI independante de
// MD_MAX72XX : beginTransaction() verrouille le bus, donc pas de collision.
void afficheurActif(bool actif) {
  SPI.beginTransaction(SPISettings(8000000, MSBFIRST, SPI_MODE0));
  digitalWrite(PIN_CS, LOW);
  for (int i = 0; i < NB_MATRICES; i++) {
    SPI.transfer(0x0C);
    SPI.transfer(actif ? 1 : 0);
  }
  digitalWrite(PIN_CS, HIGH);
  SPI.endTransaction();
}

// Appelee par la minuterie : alterne phase allumee et phase eteinte.
// L'oeil ne voit qu'une lumiere plus faible (200 cycles par seconde).
void surTimerPwm(void*) {
  pwmOn = !pwmOn;
  afficheurActif(pwmOn);
  esp_timer_start_once(timerPwm, pwmOn ? pwmTon : pwmToff);
}

// Applique une luminosite : intensite MAX7219 (0..15) + % de temps allume.
// Ne fait rien si le reglage est deja en place.
void appliquerLum(int intensite, int duty, int periodeMs) {
  if (intensite == appInt && duty == appDuty && periodeMs == appPer) return;
  appInt = intensite; appDuty = duty; appPer = periodeMs;
  esp_timer_stop(timerPwm);                  // sans effet si deja arretee
  P.setIntensity(intensite);
  pwmTon  = (uint32_t)periodeMs * 10 * duty;
  pwmToff = (uint32_t)periodeMs * 1000 - pwmTon;
  pwmOn = true;
  afficheurActif(duty > 0);
  if (duty > 0 && duty < 100) esp_timer_start_once(timerPwm, pwmTon);
  Serial.printf("[Lum] intensite=%d gradation=%d%% periode=%d ms\n", intensite, duty, periodeMs);
}

// vrai si m est dans [debut, fin[ (gere le passage de minuit)
bool dansPlage(int m, int debut, int fin) {
  return (debut <= fin) ? (m >= debut && m < fin) : (m >= debut || m < fin);
}

// Choisit la luminosite selon l'heure : nuit, aube ou jour.
// Priorites : code d'appairage, puis essai demande par le telephone, puis plage.
void gererLuminosite(bool heureOk, const struct tm& t) {
  int mode = 0;                              // 0 jour, 1 nuit, 3 aube
  if (heureOk) {
    int m = t.tm_hour * 60 + t.tm_min;
    if (dansPlage(m, regl.nuit, regl.aube)) mode = 1;
    else if (dansPlage(m, regl.aube, regl.jour)) mode = 3;
  }
  if (essaiMode >= 0) {
    if ((int32_t)(millis() - essaiFin) >= 0) essaiMode = -1;
    else mode = essaiMode;
  }
  if (codeBle >= 0)   appliquerLum(max(regl.iJour, 2), 100, 5);   // code toujours lisible
  else if (mode == 1) appliquerLum(0, regl.gNuit, regl.periode);
  else if (mode == 3) appliquerLum(regl.iAube, 100, 5);
  else                appliquerLum(regl.iJour, 100, 5);
}

// ============================================================================
//  REGLAGES : texte "cle=valeur" (une par ligne)
// ============================================================================
// Ecrit tous les reglages en texte. secret = true pour l'enregistrement en flash ;
// false pour le telephone (le mot de passe de mise a jour devient "*").
String reglagesEnTexte(bool secret) {
  char b[LG_MSG];
  snprintf(b, sizeof(b),
           "aube=%d\njour=%d\nnuit=%d\niaube=%d\nijour=%d\ngnuit=%d\nper=%d\n"
           "duree=%d\nvit=%d\ninfos=%d\nlat=%.4f\nlon=%.4f\nville=%s\nota=%s\n",
           regl.aube, regl.jour, regl.nuit, regl.iAube, regl.iJour, regl.gNuit, regl.periode,
           regl.duree, regl.vitesse, regl.infos, regl.lat, regl.lon, regl.ville,
           secret ? regl.ota : (regl.ota[0] ? "*" : ""));
  return String(b);
}

// Les trois fonctions suivantes verifient une valeur recue avant de l'accepter.
bool lireEntier(const char* v, int mini, int maxi, int& r) {
  char* fin;
  long x = strtol(v, &fin, 10);
  if (fin == v || *fin || x < mini || x > maxi) return false;
  r = (int)x;
  return true;
}

bool lireDecimal(const char* v, double mini, double maxi, double& r) {
  char* fin;
  double x = strtod(v, &fin);
  if (fin == v || *fin || !(x >= mini && x <= maxi)) return false;
  r = x;
  return true;
}

bool lireTexte(const char* v, char* r, size_t taille) {
  if (strlen(v) >= taille) return false;
  for (const char* c = v; *c; c++) if ((uint8_t)*c < 32) return false;
  strcpy(r, v);
  return true;
}

// Tout ou rien : une seule valeur incorrecte et rien n'est modifie.
bool appliquerTexte(const char* txt, Reglages& cible) {
  Reglages r = cible;
  char b[LG_MSG];
  strlcpy(b, txt, sizeof(b));
  char* sv = nullptr;
  for (char* l = strtok_r(b, "\n", &sv); l; l = strtok_r(nullptr, "\n", &sv)) {
    char* v = strchr(l, '=');
    if (!v) return false;
    *v++ = 0;
    bool ok = true;
    if      (!strcmp(l, "aube"))  ok = lireEntier(v, 0, 1439, r.aube);
    else if (!strcmp(l, "jour"))  ok = lireEntier(v, 0, 1439, r.jour);
    else if (!strcmp(l, "nuit"))  ok = lireEntier(v, 0, 1439, r.nuit);
    else if (!strcmp(l, "iaube")) ok = lireEntier(v, 0, 15, r.iAube);
    else if (!strcmp(l, "ijour")) ok = lireEntier(v, 0, 15, r.iJour);
    else if (!strcmp(l, "gnuit")) ok = lireEntier(v, 0, 100, r.gNuit) && (r.gNuit == 0 || r.gNuit >= 10);
    else if (!strcmp(l, "per"))   ok = lireEntier(v, 5, 10, r.periode) && (r.periode == 5 || r.periode == 10);
    else if (!strcmp(l, "duree")) ok = lireEntier(v, 5, 600, r.duree);
    else if (!strcmp(l, "vit"))   ok = lireEntier(v, 20, 100, r.vitesse);
    else if (!strcmp(l, "infos")) ok = lireEntier(v, 0, 127, r.infos);
    else if (!strcmp(l, "lat"))   ok = lireDecimal(v, -90, 90, r.lat) || lireDecimal(v, 999, 999, r.lat);
    else if (!strcmp(l, "lon"))   ok = lireDecimal(v, -180, 180, r.lon) || lireDecimal(v, 999, 999, r.lon);
    else if (!strcmp(l, "ville")) ok = lireTexte(v, r.ville, sizeof(r.ville));
    else if (!strcmp(l, "ota")) {            // "*" = inchange, vide = desactive
      if (strcmp(v, "*")) ok = (strlen(v) == 0 || strlen(v) >= 8) && lireTexte(v, r.ota, sizeof(r.ota));
    }
    if (!ok) { Serial.printf("[Cfg] valeur refusee : %s\n", l); return false; }
  }
  // Ordre des plages : aube < jour, nuit apres le jour ou apres minuit
  if (!(r.aube < r.jour && (r.nuit > r.jour || r.nuit < r.aube))) return false;
  if ((r.lat > 90) != (r.lon > 180)) return false;
  cible = r;
  return true;
}

// Copie pour la tache reseau ce dont elle a besoin (commune, infos cochees).
void partagerReglages() {
  xSemaphoreTake(verrou, portMAX_DELAY);
  if (pLat != regl.lat || pLon != regl.lon) { meteo.ok = false; meteo.airOk = false; }
  pLat = regl.lat; pLon = regl.lon; pInfos = regl.infos;
  xSemaphoreGive(verrou);
}

// ============================================================================
//  RESEAU (tache separee : l'affichage ne se fige jamais)
// ============================================================================
// Traduit le code d'echec WiFi de l'ESP32 en texte lisible.
const char* texteRaison(int r) {
  switch (r) {
    case 0:   return "pas de reponse";
    case 2: case 15: case 202: case 204: return "mot de passe refuse";
    case 201: case 210: case 211: case 212: return "reseau introuvable";
    case 5: case 203: return "connexion refusee par la box";
    default:  return "echec de connexion";
  }
}

// Appelee par le systeme a chaque deconnexion : on retient la raison.
void surEvenementWifi(arduino_event_id_t, arduino_event_info_t info) {
  wRaison = info.wifi_sta_disconnected.reason;
}

// Tente 3 connexions de 12 s au plus. Renvoie true si le WiFi est etabli.
bool connecter(const char* ssid, const char* pass) {
  int raison = 0;
  for (int essai = 1; essai <= 3; essai++) {
    Serial.printf("[WiFi] Connexion a '%s' (essai %d/3)\n", ssid, essai);
    WiFi.disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    wRaison = 0;
    WiFi.begin(ssid, pass[0] ? pass : nullptr);
    uint32_t t0 = millis();
    while (millis() - t0 < 12000) {
      if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[WiFi] OK  IP=%s  signal=%d dBm\n",
                      WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
        return true;
      }
      if (wRaison && millis() - t0 > 1500) break;   // echec signale par la box
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (wRaison) raison = wRaison;
    Serial.printf("[WiFi] Echec : %s (code %d)\n", texteRaison(raison), raison);
  }
  WiFi.disconnect();
  xSemaphoreTake(verrou, portMAX_DELAY);
  strlcpy(wErreur, texteRaison(raison), sizeof(wErreur));
  xSemaphoreGive(verrou);
  return false;
}

// Conserve le WiFi en memoire flash : il survit aux coupures et aux mises a jour.
void enregistrerWifi(const char* ssid, const char* pass) {
  xSemaphoreTake(verrou, portMAX_DELAY);
  strlcpy(wSsid, ssid, sizeof(wSsid));
  strlcpy(wPass, pass, sizeof(wPass));
  xSemaphoreGive(verrou);
  Preferences p;                             // instance propre a cette tache
  if (p.begin("wifi", false)) {
    p.putString("ssid", ssid);
    p.putString("pass", pass);
    p.end();
  }
}

// Prepare pour le telephone la liste "nom <tab> signal <tab> protege".
void chercherReseaux() {
  int avant = wEtat;
  wEtat = NET_SCAN;
  Serial.println("[WiFi] Recherche des reseaux...");
  int n = WiFi.scanNetworks();
  String r;
  for (int i = 0; i < n; i++) {              // deja tries par puissance
    String s = WiFi.SSID(i);
    if (!s.length() || s.indexOf('\n') >= 0 || s.indexOf('\t') >= 0) continue;
    if (r.startsWith(s + "\t") || r.indexOf("\n" + s + "\t") >= 0) continue;
    String l = s + "\t" + String((int)WiFi.RSSI(i)) + "\t" +
               (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "0" : "1") + "\n";
    if (r.length() + l.length() > 480) break;
    r += l;
  }
  WiFi.scanDelete();
  Serial.printf("[WiFi] %d reseau(x) trouve(s)\n", n < 0 ? 0 : n);
  xSemaphoreTake(verrou, portMAX_DELAY);
  txtReseaux = r;
  xSemaphoreGive(verrou);
  nScan = nScan + 1;
  wEtat = avant;
}

// Position juste apres "cle": dans la section demandee, ou -1
int trouver(const String& s, const char* section, const char* cle) {
  int i = 0;
  if (section[0]) {
    i = s.indexOf(String("\"") + section + "\":{");
    if (i < 0) return -1;
  }
  String k = String("\"") + cle + "\":";
  i = s.indexOf(k, i);
  return i < 0 ? -1 : i + (int)k.length();
}

// Element n d'un tableau JSON simple, ou valeur seule
bool jsonValeur(const String& s, const char* section, const char* cle, int n, String& r) {
  int i = trouver(s, section, cle);
  if (i < 0) return false;
  if (s[i] == '[') {
    i++;
    int fin = s.indexOf(']', i);
    while (n-- > 0) {
      i = s.indexOf(',', i);
      if (i < 0 || i > fin) return false;
      i++;
    }
  }
  int j = i;
  while (j < (int)s.length() && s[j] != ',' && s[j] != ']' && s[j] != '}') j++;
  r = s.substring(i, j);
  r.replace("\"", "");
  r.trim();
  return r.length() && r != "null";
}

// Telecharge une page HTTPS dans "corps". Renvoie false au moindre probleme.
bool telecharger(const String& url, String& corps) {
  NetworkClientSecure client;
  client.setInsecure();                      // donnees publiques, aucun secret envoye
  client.setHandshakeTimeout(15);
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  bool ok = (code == HTTP_CODE_OK) && http.getSize() < 8000;
  if (ok) corps = http.getString();
  http.end();
  if (!ok) Serial.printf("[Net] Echec (code %d), RAM libre %lu\n", code, (unsigned long)ESP.getFreeHeap());
  return ok && corps.length();
}

// Interroge Open-Meteo : meteo, puis qualite de l'air si elle est cochee.
// Les valeurs ne sont remplacees que si la reponse est complete.
bool majMeteo(double lat, double lon, int infos) {
  bool tout = true;
  String c, v;
  String pos = "latitude=" + String(lat, 4) + "&longitude=" + String(lon, 4) + "&timezone=auto";
  if (infos & 0x1E) {
    Meteo m;
    bool ok = telecharger("https://api.open-meteo.com/v1/forecast?" + pos +
        "&current=temperature_2m&hourly=precipitation_probability&forecast_hours=1"
        "&daily=temperature_2m_max,temperature_2m_min,sunrise,sunset&forecast_days=2", c);
    if (ok && (ok = jsonValeur(c, "current", "temperature_2m", 0, v))) m.temp = lroundf(v.toFloat());
    if (ok && jsonValeur(c, "hourly", "precipitation_probability", 0, v)) m.pluie = v.toInt();
    if (ok && (ok = jsonValeur(c, "daily", "temperature_2m_min", 1, v))) m.mini = lroundf(v.toFloat());
    if (ok && (ok = jsonValeur(c, "daily", "temperature_2m_max", 1, v))) m.maxi = lroundf(v.toFloat());
    if (ok && jsonValeur(c, "daily", "sunrise", 0, v) && v.length() >= 16) strlcpy(m.lever, v.c_str() + 11, 6);
    if (ok && jsonValeur(c, "daily", "sunset", 0, v) && v.length() >= 16) strlcpy(m.coucher, v.c_str() + 11, 6);
    if (ok) {
      xSemaphoreTake(verrou, portMAX_DELAY);
      if (lat == pLat && lon == pLon) {      // commune inchangee entre-temps
        meteo.temp = m.temp; meteo.pluie = m.pluie; meteo.mini = m.mini; meteo.maxi = m.maxi;
        strcpy(meteo.lever, m.lever); strcpy(meteo.coucher, m.coucher);
        meteo.t = millis(); meteo.ok = true;
      }
      xSemaphoreGive(verrou);
      Serial.printf("[Meteo] %d C, pluie %d %%, demain %d/%d C\n", m.temp, m.pluie, m.mini, m.maxi);
    }
    tout &= ok;
  }
  if (infos & 0x20) {
    bool ok = telecharger("https://air-quality-api.open-meteo.com/v1/air-quality?" + pos +
                          "&current=european_aqi", c) && jsonValeur(c, "current", "european_aqi", 0, v);
    if (ok) {
      xSemaphoreTake(verrou, portMAX_DELAY);
      if (lat == pLat && lon == pLon) { meteo.air = v.toInt(); meteo.tAir = millis(); meteo.airOk = true; }
      xSemaphoreGive(verrou);
    }
    tout &= ok;
  }
  return tout;
}

// Couleur EDF Tempo de demain (option de contrat EDF : bleu, blanc, rouge).
bool majTempo() {
  String c, v;
  if (!telecharger("https://www.calendrier-tempo.fr/api/tomorrow", c)) return false;
  const char* coul = "";
  if (jsonValeur(c, "", "couleur", 0, v)) {
    if (v == "BLEU") coul = "Bleu"; else if (v == "BLANC") coul = "Blanc"; else if (v == "ROUGE") coul = "Rouge";
  }
  xSemaphoreTake(verrou, portMAX_DELAY);
  strlcpy(meteo.tempo, coul, sizeof(meteo.tempo));
  meteo.tempoOk = coul[0] != 0;              // vide tant que RTE n'a pas publie
  meteo.tTempo = millis();
  xSemaphoreGive(verrou);
  return true;
}

// Tache reseau : traite les ordres recus, garde le WiFi connecte, relance NTP
// a chaque connexion, puis rafraichit meteo (15 min) et Tempo (30 min).
void tacheReseau(void*) {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);              // la reconnexion est geree ici
  WiFi.setHostname(nomHorloge);
  WiFi.onEvent(surEvenementWifi, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  // Ne PAS appeler WiFi.setSleep(false) : interdit quand le Bluetooth est actif.
  char ssid[33], pass[65];
  uint32_t tEssai = 0, attente = 0, tMeteo = 0, attMeteo = 0, tTempo = 0, attTempo = 0;
  for (;;) {
    OrdreNet o;
    if (xQueueReceive(fileNet, &o, pdMS_TO_TICKS(500)) == pdTRUE) {
      if (o.op == O_SCAN) {
        chercherReseaux();
      } else if (o.op == O_WIFI) {
        wEssai = 1;
        wEtat = NET_CONNEXION;
        if (connecter(o.ssid, o.pass)) {
          enregistrerWifi(o.ssid, o.pass);
          wEssai = 2; wEtat = NET_OK;
          demandeNtp = true; attMeteo = attTempo = 0;
        } else {
          wEssai = 3; wEtat = NET_ECHEC;       // l'ancien WiFi est conserve
          attente = 0;
        }
      } else if (o.op == O_OUBLI) {
        enregistrerWifi("", "");
        WiFi.disconnect();
        wEtat = NET_AUCUN; wEssai = 0;
      } else if (o.op == O_METEO) {
        attMeteo = attTempo = 0;
      }
    }

    xSemaphoreTake(verrou, portMAX_DELAY);
    strcpy(ssid, wSsid); strcpy(pass, wPass);
    double lat = pLat, lon = pLon;
    int infos = pInfos;
    xSemaphoreGive(verrou);
    if (!ssid[0]) { wEtat = NET_AUCUN; continue; }

    if (WiFi.status() != WL_CONNECTED) {
      if (millis() - tEssai >= attente) {
        wEtat = NET_CONNEXION;
        if (connecter(ssid, pass)) {
          wEtat = NET_OK; attente = 0;
          demandeNtp = true; attMeteo = attTempo = 0;
        } else {
          wEtat = NET_ECHEC;
          attente = attente ? min(attente * 2, (uint32_t)120000) : 10000;
        }
        tEssai = millis();
      }
      continue;
    }
    wEtat = NET_OK;
    if (demandeNtp) { demandeNtp = false; configTzTime(FUSEAU, NTP1, NTP2); }

    if (lat <= 90 && (infos & 0x3E) && millis() - tMeteo >= attMeteo) {
      bool ok = majMeteo(lat, lon, infos);
      tMeteo = millis();
      attMeteo = ok ? 900000UL : 180000UL;   // 15 min, ou 3 min apres un echec
    }
    if ((infos & 0x40) && millis() - tTempo >= attTempo) {
      bool ok = majTempo();
      tTempo = millis();
      attTempo = ok ? 1800000UL : 300000UL;  // 30 min, ou 5 min apres un echec
    }
  }
}

// ============================================================================
//  BLUETOOTH
// ============================================================================
// Ces fonctions s'executent dans la tache Bluetooth : elles deposent le message,
// loop() fait le travail.
void deposer(bool config, BLECharacteristic& c) {
  static Message m;                          // une seule tache Bluetooth l'utilise
  size_t n = 0;
  String s = c.getStringValue();
  n = s.length();
  m.config = config;
  if (n == 0 || n >= LG_MSG) { if (config) { cfgRes = 2; cfgSeq = cfgSeq + 1; } return; }
  memcpy(m.txt, s.c_str(), n + 1);
  if (xQueueSend(fileMsg, &m, 0) != pdTRUE && config) { cfgRes = 2; cfgSeq = cfgSeq + 1; }
}

// Etat courant lu par le telephone toutes les 2 secondes.
String etatEnTexte() {
  char ssid[33], err[40];
  long age = -1;
  xSemaphoreTake(verrou, portMAX_DELAY);
  strcpy(ssid, wSsid); strcpy(err, wErreur);
  if (meteo.ok) age = (millis() - meteo.t) / 60000;
  xSemaphoreGive(verrou);
  bool co = WiFi.status() == WL_CONNECTED;
  char b[LG_MSG];
  snprintf(b, sizeof(b),
           "v=%d\nwifi=%d\nssid=%s\nip=%s\nrssi=%d\nerr=%s\nessai=%d\nscan=%d\n"
           "cfg=%d\ncfgseq=%d\nntp=%d\nup=%lu\nram=%lu\nmeteo=%ld\n",
           VERSION_PROG, (int)wEtat, ssid, co ? WiFi.localIP().toString().c_str() : "",
           co ? (int)WiFi.RSSI() : 0, err, (int)wEssai, (int)nScan, (int)cfgRes, (int)cfgSeq,
           time(nullptr) > 1700000000 ? 1 : 0, (unsigned long)(esp_timer_get_time() / 1000000),
           (unsigned long)ESP.getFreeHeap(), age);
  return String(b);
}

// Demarre le Bluetooth : nom, code d'appairage aleatoire, 4 caracteristiques.
// Toutes exigent un telephone appaire avec le code affiche sur les LED.
void demarrerBluetooth() {
  BTStatus st = BLE.begin(nomHorloge);
  if (!st) { Serial.printf("[BLE] ECHEC : %s\n", st.toString()); return; }

  BLESecurity sec = BLE.getSecurity();
  sec.setIOCapability(BLEIOCapability::DisplayOnly);
  sec.setAuthenticationMode(true, true, true);     // memorisation, code, chiffrement moderne
  sec.setRandomPassKey();
  sec.regenPassKeyOnConnect(true);                 // un code different a chaque appairage
  sec.onPassKeyDisplay([](const BLEConnInfo&, uint32_t code) { codeBle = (int32_t)code; });
  sec.onAuthenticationComplete([](const BLEConnInfo& c, bool ok) {
    ok = ok && c.isAuthenticated();
    codeBle = -1;
    bleAuth = ok;
    Serial.printf("[BLE] Appairage %s\n", ok ? "OK" : "refuse");
  });

  bleServeur = BLE.createServer();
  bleServeur.onConnect([](BLEServer&, const BLEConnInfo& c) {
    bleHandle = c.getHandle(); bleDepuis = millis(); bleAuth = false; bleConnecte = true;
    Serial.println("[BLE] Telephone connecte");
  });
  bleServeur.onDisconnect([](BLEServer&, const BLEConnInfo&, uint8_t) {
    codeBle = -1; bleConnecte = false; bleAuth = false;
    Serial.println("[BLE] Telephone deconnecte");
  });

  BLEService svc = bleServeur.createService(BLEUUID(UUID_SERVICE), 20);
  cConfig  = svc.createCharacteristic(BLEUUID(UUID_CONFIG), BLEProperty::Read | BLEProperty::Write,
                                      BLEPermission::ReadWriteAuthenticated);
  cOrdre   = svc.createCharacteristic(BLEUUID(UUID_ORDRE), BLEProperty::Write,
                                      BLEPermission::WriteAuthenticated);
  cEtat    = svc.createCharacteristic(BLEUUID(UUID_ETAT), BLEProperty::Read,
                                      BLEPermission::ReadAuthenticated);
  cReseaux = svc.createCharacteristic(BLEUUID(UUID_RESEAUX), BLEProperty::Read,
                                      BLEPermission::ReadAuthenticated);
  cConfig.onWrite([](BLECharacteristic& c, const BLEConnInfo&) { deposer(true, c); });
  cOrdre.onWrite([](BLECharacteristic& c, const BLEConnInfo&) { deposer(false, c); });
  cConfig.setValue(reglagesEnTexte(false));
  cEtat.setValue(etatEnTexte());
  cReseaux.setValue(String(""));

  st = bleServeur.start();
  if (!st) { Serial.printf("[BLE] ECHEC serveur : %s\n", st.toString()); return; }
  BLEAdvertising adv = BLE.getAdvertising();
  adv.addServiceUUID(BLEUUID(UUID_SERVICE));
  adv.setScanResponse(true);                       // le nom "Horloge-XXXX"
  adv.setInterval(300, 500);
  st = adv.start();
  if (!st) { Serial.printf("[BLE] ECHEC annonce : %s\n", st.toString()); return; }
  bleOk = true;
  Serial.printf("[BLE] Pret, nom : %s\n", nomHorloge);
}

// Transmet un ordre a la tache reseau.
void envoyerNet(int op, const char* ssid = "", const char* pass = "") {
  OrdreNet o;
  o.op = op;
  strlcpy(o.ssid, ssid, sizeof(o.ssid));
  strlcpy(o.pass, pass, sizeof(o.pass));
  if (op == O_WIFI) wEssai = 1;
  if (xQueueSend(fileNet, &o, 0) != pdTRUE && op == O_WIFI) wEssai = 3;
}

// Execute un ordre du telephone : scan, wifi, oubli, meteo, essai, reboot, usine.
void traiterOrdre(char* txt) {
  char* arg = strchr(txt, '\n');
  if (arg) *arg++ = 0;
  if (!strcmp(txt, "scan")) envoyerNet(O_SCAN);
  else if (!strcmp(txt, "meteo")) envoyerNet(O_METEO);
  else if (!strcmp(txt, "oubli")) envoyerNet(O_OUBLI);
  else if (!strcmp(txt, "wifi") && arg) {
    char* pass = strchr(arg, '\n');
    if (pass) *pass++ = 0; else pass = arg + strlen(arg);
    size_t ls = strlen(arg), lp = strlen(pass);
    if (ls >= 1 && ls <= 32 && (lp == 0 || (lp >= 8 && lp <= 64))) envoyerNet(O_WIFI, arg, pass);
    else wEssai = 3;
  }
  else if (!strcmp(txt, "essai") && arg) {
    int m;
    if (lireEntier(arg, 0, 3, m) && m != 2) { essaiMode = m; essaiFin = millis() + 20000; }
  }
  else if (!strcmp(txt, "reboot")) { Serial.println("[Sys] Redemarrage demande"); delay(500); ESP.restart(); }
  else if (!strcmp(txt, "usine")) {
    Serial.println("[Sys] Retour aux reglages d'usine");
    prefs.clear();
    enregistrerWifi("", "");
    BLE.getSecurity().deleteAllBonds();
    delay(500);
    ESP.restart();
  }
}

// Traite les messages deposes par la tache Bluetooth et met a jour l'etat.
void gererBluetooth() {
  static Message m;
  while (xQueueReceive(fileMsg, &m, 0) == pdTRUE) {
    if (!m.config) { traiterOrdre(m.txt); continue; }
    if (appliquerTexte(m.txt, regl)) {
      prefs.putString("cfg", reglagesEnTexte(true));
      partagerReglages();
      envoyerNet(O_METEO);
      cfgRes = 1;
      Serial.println("[Cfg] Reglages enregistres");
    } else {
      cfgRes = 2;
    }
    cfgSeq = cfgSeq + 1;
    if (bleOk) cConfig.setValue(reglagesEnTexte(false));
  }
  if (!bleOk || !bleConnecte) return;
  static uint32_t t = 0;
  static int scanVu = 0;
  if (millis() - t >= 500) {
    t = millis();
    cEtat.setValue(etatEnTexte());
    if (scanVu != nScan) {
      xSemaphoreTake(verrou, portMAX_DELAY);
      String r = txtReseaux;
      xSemaphoreGive(verrou);
      cReseaux.setValue(r);
      scanVu = nScan;
    }
  }
  // Un appareil inconnu ne doit pas bloquer l'horloge
  if (!bleAuth && millis() - bleDepuis > 90000) {
    bleDepuis = millis();
    bleServeur.disconnect(bleHandle);
  }
}

// ============================================================================
//  AFFICHAGE
// ============================================================================
Etat     etat = INTRO;
uint32_t tEtat = 0;
int      derniereSec = -1, infoCour = -1;
char     bufTexte[24], bufDefil[96];         // MD_Parola garde un pointeur dessus

// Texte immobile et centre : 32 colonnes au maximum, sinon il est coupe.
void afficherFixe(const char* t) {
  strlcpy(bufTexte, t, sizeof(bufTexte));
  P.displayClear();
  P.setTextAlignment(PA_CENTER);
  P.print(bufTexte);
}

// Texte defilant, de droite a gauche. La fin est signalee par displayAnimate().
void defiler(const char* t) {
  strlcpy(bufDefil, t, sizeof(bufDefil));
  P.displayClear();
  P.displayScroll(bufDefil, PA_LEFT, PA_SCROLL_LEFT, regl.vitesse);
}

const char* const JOURS[] = {"Dimanche", "Lundi", "Mardi", "Mercredi", "Jeudi", "Vendredi", "Samedi"};
const char* const MOIS[] = {"Jan.", "Fev.", "Mar.", "Avr.", "Mai", "Juin", "Juil.", "Aou.", "Sep.", "Oct.", "Nov.", "Dec."};

// \xE9, \xE8, \xEA = lettres accentuees dans la police (codage Latin-1).
const char* texteAir(int a) {                // indice europeen
  if (a <= 20) return "bon";
  if (a <= 40) return "moyen";
  if (a <= 60) return "d\xE9grad\xE9";
  if (a <= 80) return "mauvais";
  if (a <= 100) return "tr\xE8s mauvais";
  return "extr\xEAmement mauvais";
}

// Prepare le texte de l'information i ; false si desactivee ou indisponible
bool texteInfo(int i, const struct tm& t, char* b, size_t n) {
  if (!(regl.infos & (1 << i))) return false;
  if (i == 0) {
    snprintf(b, n, "%s %d %s %d", JOURS[t.tm_wday % 7], t.tm_mday, MOIS[t.tm_mon % 12], t.tm_year + 1900);
    return true;
  }
  const uint32_t PERIME = 3UL * 3600 * 1000;       // au-dela de 3 h : on n'affiche plus
  xSemaphoreTake(verrou, portMAX_DELAY);
  Meteo m = meteo;
  xSemaphoreGive(verrou);
  bool frais = m.ok && millis() - m.t < PERIME;
  switch (i) {
    case 1: if (frais) snprintf(b, n, "Ext. %d\xB0" "C", m.temp); return frais;
    case 2: frais = frais && m.pluie >= 0; if (frais) snprintf(b, n, "Pluie %d%%", m.pluie); return frais;
    case 3: if (frais) snprintf(b, n, "Demain %d/%d\xB0" "C", m.mini, m.maxi); return frais;
    case 4: frais = frais && m.lever[0] && m.coucher[0];
            if (frais) snprintf(b, n, "Soleil %s - %s", m.lever, m.coucher); return frais;
    case 5: frais = m.airOk && millis() - m.tAir < PERIME;
            if (frais) snprintf(b, n, "Air %s", texteAir(m.air)); return frais;
    case 6: frais = m.tempoOk && millis() - m.tTempo < PERIME;
            if (frais) snprintf(b, n, "EDF Tempo demain : %s", m.tempo); return frais;
  }
  return false;
}

// Change l'etat de l'affichage et remet son chronometre a zero.
void allerA(Etat e) { etat = e; tEtat = millis(); derniereSec = -1; }

// Lance l'information suivante, ou revient a l'heure s'il n'y en a plus
void infoSuivante(const struct tm& t) {
  char b[96];
  while (++infoCour < 7) {
    if (texteInfo(infoCour, t, b, sizeof(b))) { defiler(b); allerA(INFO); return; }
  }
  infoCour = -1;
  allerA(HEURE);
}

// Coeur de l'affichage, appele a chaque tour de loop() ; ne bloque jamais.
void gererAffichage(bool heureOk, const struct tm& t) {
  static int32_t codeVu = -1;
  int32_t code = codeBle;
  if (code >= 0 && code != codeVu) {
    char b[12];
    snprintf(b, sizeof(b), "%06ld", (long)code);
    codeVu = code;
    afficherFixe(b);
    allerA(CODE);
    Serial.printf("[BLE] Code affiche : %s\n", b);
    return;
  }
  uint32_t depuis = millis() - tEtat;

  switch (etat) {
    case CODE:
      if (code < 0) { codeVu = -1; infoCour = -1; allerA(heureOk ? HEURE : ATTENTE); }
      break;

    case INTRO:
      if (P.displayAnimate()) allerA(ATTENTE);
      break;

    case ATTENTE:                            // heure pas encore connue
      if (heureOk) { afficherFixe("NTP OK"); allerA(NTPOK); break; }
      {
        // Pas de WiFi : "WiFi ??".  WiFi present mais heure pas encore recue : "--:--".
        // \x01 est un caractere vide de la police : il elargit l'espace d'une colonne,
        // car un vrai espace ferait depasser le texte des 32 colonnes.
        const char* voulu = (wEtat == NET_OK) ? "--:--" : "WiFi\x01??";
        if (derniereSec == -1 || (derniereSec == 0 && strcmp(voulu, bufTexte))) {
          afficherFixe(voulu);
          derniereSec = 0;
        }
      }
      if (derniereSec == 0 && depuis > 5000) {
        char b[64];
        snprintf(b, sizeof(b), "%s : reglage par Bluetooth", nomHorloge);
        defiler(wEtat == NET_AUCUN ? b :
                wEtat == NET_ECHEC ? "WiFi : echec de connexion" :
                wEtat == NET_OK ? "Attente de l'heure Internet" : "Connexion WiFi");
        derniereSec = 1;
      }
      if (derniereSec == 1 && P.displayAnimate()) allerA(ATTENTE);
      break;

    case NTPOK:
      if (depuis >= 1500) allerA(HEURE);
      break;

    case HEURE:
      if (!heureOk) { allerA(ATTENTE); break; }
      if (t.tm_sec != derniereSec) {
        char b[12];
        derniereSec = t.tm_sec;
        snprintf(b, sizeof(b), "%02d:%02d:%02d", t.tm_hour % 24, t.tm_min % 60, t.tm_sec % 61);
        strlcpy(bufTexte, b, sizeof(bufTexte));
        P.setTextAlignment(PA_CENTER);
        P.print(bufTexte);
      }
      if (depuis >= (uint32_t)regl.duree * 1000) { infoCour = -1; infoSuivante(t); }
      break;

    case INFO:
      if (P.displayAnimate()) infoSuivante(t);   // chaque texte defile en entier
      break;
  }
}

// ============================================================================
//  MISE A JOUR DU PROGRAMME PAR WIFI (active si un mot de passe est defini)
// ============================================================================
// Quand un mot de passe est defini depuis le telephone, l'horloge devient un "port
// reseau" dans l'IDE Arduino (Outils > Port > Horloge-XXXX). L'IDE compile ce
// fichier .ino et l'envoie par WiFi. La nouvelle version est ecrite dans une
// seconde zone de memoire : si le transfert echoue, l'ancienne reste active.
// WiFi, reglages et telephones appaires sont conserves.
void gererOta() {
  static bool actif = false;
  static char mdp[33] = "";
  bool voulu = regl.ota[0] && WiFi.status() == WL_CONNECTED;
  if (actif && (!voulu || strcmp(mdp, regl.ota))) { ArduinoOTA.end(); actif = false; }
  if (voulu && !actif) {
    strcpy(mdp, regl.ota);
    ArduinoOTA.setHostname(nomHorloge);
    ArduinoOTA.setPassword(mdp);
    ArduinoOTA.onStart([]() { appliquerLum(2, 100, 5); afficherFixe("MAJ..."); });
    ArduinoOTA.onEnd([]() { afficherFixe("OK !"); });
    ArduinoOTA.onError([](ota_error_t) { infoCour = -1; allerA(HEURE); });
    ArduinoOTA.begin();
    actif = true;
    Serial.println("[OTA] Mise a jour WiFi active");
  }
  if (actif) ArduinoOTA.handle();
}

// ============================================================================
//  SETUP / LOOP
// ============================================================================
// Execute une seule fois a la mise sous tension.
void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.printf("\n=== Horloge ESP32-C3 Bluetooth v%d ===\n", VERSION_PROG);

  // Nom propre a chaque carte : plusieurs horloges peuvent cohabiter
  uint64_t mac = ESP.getEfuseMac();
  snprintf(nomHorloge, sizeof(nomHorloge), "Horloge-%02X%02X",
           (unsigned)((mac >> 32) & 0xFF), (unsigned)((mac >> 40) & 0xFF));

  verrou  = xSemaphoreCreateMutex();
  fileMsg = xQueueCreate(3, sizeof(Message));
  fileNet = xQueueCreate(4, sizeof(OrdreNet));

  // Afficheur en premier : il montre toujours quelque chose
  SPI.begin(PIN_CLK, -1, PIN_DIN, PIN_CS);
  P.begin();
  esp_timer_create_args_t a = {};
  a.callback = surTimerPwm;
  a.name = "pwm_lum";
  ESP_ERROR_CHECK(esp_timer_create(&a, &timerPwm));
  P.setFont(TEST_SB);

  // Reglages enregistres
  prefs.begin("horloge", false);
  String cfg = prefs.getString("cfg", "");
  if (cfg.length() && !appliquerTexte(cfg.c_str(), regl)) Serial.println("[Cfg] Illisible : valeurs d'usine");
  Preferences p;
  if (p.begin("wifi", false)) {
    strlcpy(wSsid, p.getString("ssid", "").c_str(), sizeof(wSsid));
    strlcpy(wPass, p.getString("pass", "").c_str(), sizeof(wPass));
    p.end();
  }
  Serial.printf("[WiFi] Reseau enregistre : %s\n", wSsid[0] ? wSsid : "(aucun)");
  partagerReglages();
  setenv("TZ", FUSEAU, 1);
  tzset();
  appliquerLum(regl.iJour, 100, 5);

  demarrerBluetooth();
  xTaskCreate(tacheReseau, "reseau", 12288, nullptr, 1, nullptr);
  defiler("LaboSeb Sync. WIFI");
  allerA(INTRO);
  Serial.printf("[Sys] Pret, RAM libre %lu octets\n", (unsigned long)ESP.getFreeHeap());
}

// Tourne en permanence, environ 500 fois par seconde.
void loop() {
  struct tm t = {};
  time_t maintenant = time(nullptr);
  localtime_r(&maintenant, &t);
  bool heureOk = maintenant > 1700000000;    // fausse tant que NTP n'a pas repondu
  gererBluetooth();
  gererLuminosite(heureOk, t);
  gererAffichage(heureOk, t);
  gererOta();
  delay(2);
}
