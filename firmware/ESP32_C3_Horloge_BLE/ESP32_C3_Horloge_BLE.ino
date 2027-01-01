// ============================================================================
//  ESP32-C3 - HORLOGE NTP / DATE / METEO - reglages par Bluetooth (BLE)
//  Afficheur 4 matrices MAX7219 FC16 (32 x 8)
//
//  Version 24 - 01/01/2027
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
//    Textes des infos     : texteInfo() (complet) et texteCourt() (fixe)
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
#include <memory>
#include "test_sba_Fonts_Data.h"

#define VERSION_PROG 24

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
#define NB_INFOS 9
struct Reglages {
  int aube = 330, jour = 420, nuit = 1380;   // minutes : 05h30, 07h00, 23h00
  int iAube = 1, iJour = 2;                  // intensites MAX7219 0..15
  int gNuit = 25;                            // nuit : 0=eteint, 10..100 = % du niveau 0
  int periode = 5;                           // decoupage : 5 ms (200 Hz) ou 10 ms (100 Hz)
  int duree = 8;                             // secondes d'heure entre deux infos
  int vitesse = 40;                          // ms par colonne de defilement
  int infos = 0x187;                         // bit0 date, 1 temp, 2 pluie, 3 demain,
                                             // 4 soleil, 5 air, 6 Tempo, 7 vent, 8 QNH
  char ordre[NB_INFOS + 1] = "012783456";    // ordre de passage ; 0 = date, toujours en tete
  int favoris = 0x002;                       // memes bits : passent une fois sur deux
  int court = 1;                             // 1 = texte court et fixe, 0 = nom + defilement
  int nuitSeule = 1;                         // 1 = la nuit, l'heure seule
  int source = 1;                            // 0 Open-Meteo auto, 1 Meteo-France, 2 MET Norway
  int noeuds = 0;                            // vent : 0 = km/h, 1 = noeuds (kt)
  int rafales = 0;                           // 1 = ajouter les rafales
  double lat = 999, lon = 999;               // 999 = commune non choisie
  char ville[33] = "";
  char ota[33] = "";                         // mot de passe de mise a jour WiFi
};
Reglages regl;                               // modifie uniquement par loop()

Preferences prefs;
char nomHorloge[16] = "Horloge";           // complete par la fin de l'adresse MAC : Horloge-A1B2
SemaphoreHandle_t verrou;                    // protege les donnees partagees ci-dessous

// --- Donnees partagees entre loop() et la tache reseau ----------------------
#define RIEN -999                            // mesure absente
struct Meteo {
  bool ok = false, airOk = false, tempoOk = false;
  uint32_t t = 0, tAir = 0, tTempo = 0;
  int temp = 0, mini = RIEN, maxi = RIEN, air = RIEN;
  int pluie = RIEN;                          // risque en %, si la source le donne
  int pluieMm = RIEN;                        // sinon quantite, en dixiemes de mm
  int ventDir = RIEN, vent = RIEN, rafale = RIEN;   // degres (d'ou il vient), km/h
  int qnh = RIEN;                            // hPa
  char tempo[8] = "";
} meteo;
double pLat = 999, pLon = 999;               // copies pour la tache reseau
int    pInfos = 0, pSource = 1;
char   wSsid[33] = "", wPass[65] = "";       // WiFi enregistre
char   wErreur[40] = "";
String txtReseaux;

enum { NET_AUCUN, NET_CONNEXION, NET_OK, NET_ECHEC, NET_SCAN };
std::atomic<int> wEtat{NET_AUCUN};
std::atomic<int> wEssai{0};                    // 0 rien, 1 en cours, 2 reussi, 3 echec
std::atomic<int> nScan{0};
std::atomic<int> wRaison{0};
std::atomic<bool> demandeNtp{false};
// Diagnostic affiche dans la page : pourquoi la meteo manque
enum { D_ATTENTE, D_OK, D_COMMUNE, D_MEMOIRE, D_SERVEUR, D_REPONSE };
std::atomic<int> diagMeteo{D_ATTENTE}, diagAir{D_ATTENTE};
std::atomic<int> codeMeteo{0}, srcMeteo{-1};   // dernier code, source qui a repondu
bool debutTour = true;                         // le prochain passage commence par la date
std::atomic<bool> demandeClin{false};          // clignotement de confirmation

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
int      clinPas = -1;                       // confirmation en cours, -1 = non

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
  else if (mode == 1 && regl.gNuit == 0 && clinPas >= 0) appliquerLum(0, 100, 5);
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
           "duree=%d\nvit=%d\ninfos=%d\nordre=%s\nfav=%d\ncourt=%d\nseule=%d\nsrc=%d\nkt=%d\nraf=%d\nlat=%.4f\nlon=%.4f\nville=%s\nota=%s\n",
           regl.aube, regl.jour, regl.nuit, regl.iAube, regl.iJour, regl.gNuit, regl.periode,
           regl.duree, regl.vitesse, regl.infos, regl.ordre, regl.favoris, regl.court, regl.nuitSeule,
           regl.source, regl.noeuds, regl.rafales, regl.lat, regl.lon, regl.ville,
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

// Ordre de passage : chaque numero d'information une seule fois, la date (0) en tete.
bool lireOrdre(const char* v, char* r) {
  if (strlen(v) != NB_INFOS || v[0] != '0') return false;
  int vus = 0;
  for (const char* c = v; *c; c++) {
    if (*c < '0' || *c >= '0' + NB_INFOS) return false;
    vus |= 1 << (*c - '0');
  }
  if (vus != (1 << NB_INFOS) - 1) return false;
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
    else if (!strcmp(l, "duree")) ok = lireEntier(v, 3, 600, r.duree);
    else if (!strcmp(l, "vit"))   ok = lireEntier(v, 20, 100, r.vitesse);
    else if (!strcmp(l, "infos")) ok = lireEntier(v, 0, 511, r.infos);
    else if (!strcmp(l, "ordre")) ok = lireOrdre(v, r.ordre);
    else if (!strcmp(l, "fav"))   ok = lireEntier(v, 0, 511, r.favoris);
    else if (!strcmp(l, "court")) ok = lireEntier(v, 0, 1, r.court);
    else if (!strcmp(l, "seule")) ok = lireEntier(v, 0, 1, r.nuitSeule);
    else if (!strcmp(l, "src"))   ok = lireEntier(v, 0, 2, r.source);
    else if (!strcmp(l, "kt"))    ok = lireEntier(v, 0, 1, r.noeuds);
    else if (!strcmp(l, "raf"))   ok = lireEntier(v, 0, 1, r.rafales);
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
  pLat = regl.lat; pLon = regl.lon; pInfos = regl.infos; pSource = regl.source;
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

// Execute une requete deja preparee ; la reponse va dans corps, ou au fil de l'eau
// dans puits. Renvoie le code HTTP (200 = bon), ou un nombre negatif.
int lancerRequete(NetworkClient& client, const String& url, String* corps, Stream* puits) {
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  http.setUserAgent("HorlogeLED/24 https://github.com/laboseb/horloge");   // exige par MET Norway
  if (!http.begin(client, url)) return -100;
  int code = http.GET();
  if (code == HTTP_CODE_OK) {
    if (puits) http.writeToStream(puits);
    else if (http.getSize() < 8000) *corps = http.getString();
  }
  http.end();
  return code;
}

// Telecharge une page. Le HTTPS demande environ 45 Ko de memoire, rare quand le
// Bluetooth et le WiFi tournent ensemble. Si clairPermis, on reessaie donc en HTTP
// simple, tres econome : les donnees meteo sont publiques.
// diag recoit la cause d'un echec.
bool telecharger(const char* adresse, String* corps, Stream* puits, bool clairPermis, int& diag) {
  static int clairPendant = 0;               // evite de retenter le HTTPS a chaque fois
  int code = 0;
  diag = D_SERVEUR;
  if (!(clairPermis && clairPendant > 0)) {
    unsigned long bloc = ESP.getMaxAllocHeap();
    char err[100] = "";
    int e = 0;
    {
      NetworkClientSecure client;
      client.setInsecure();                  // donnees publiques, aucun secret envoye
      client.setHandshakeTimeout(15);
      code = lancerRequete(client, String("https://") + adresse, corps, puits);
      if (code < 0) e = client.lastError(err, sizeof(err));
    }
    if (code == HTTP_CODE_OK) { codeMeteo = code; diag = D_OK; return true; }
    if (code < 0 && (bloc < 45000 || e == -0x7F00 || strstr(err, "alloc"))) diag = D_MEMOIRE;
    Serial.printf("[Net] HTTPS : echec %d (%d %s), RAM libre %lu, plus grand bloc %lu\n",
                  code, e, err, (unsigned long)ESP.getFreeHeap(), bloc);
  }
  if (clairPermis) {
    NetworkClient client;
    code = lancerRequete(client, String("http://") + adresse, corps, puits);
    if (code == HTTP_CODE_OK) {
      clairPendant = clairPendant > 0 ? clairPendant - 1 : 20;
      codeMeteo = code; diag = D_OK;
      return true;
    }
    clairPendant = 0;
    Serial.printf("[Net] HTTP : echec %d\n", code);
  }
  codeMeteo = code;
  return false;
}

// QNH : pression ramenee au niveau de la mer avec l'atmosphere standard (OACI),
// a partir de la pression au sol (hPa) et de l'altitude (m). Arrondi a l'hectopascal
// inferieur, comme en aeronautique. Valeur de MODELE : ne convient pas au vol.
int calculerQnh(float sol, float altitude) {
  return (int)floorf(powf(powf(sol, 0.190263f) + 8.417286e-5f * altitude, 1 / 0.190263f));
}

// --- Sources 0 et 1 : Open-Meteo (melange automatique, ou modeles Meteo-France)
bool lireOpenMeteo(double lat, double lon, bool meteoFrance, Meteo& m, int& diag) {
  char url[420];
  snprintf(url, sizeof(url),
           "api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&timezone=auto%s"
           "&current=temperature_2m,wind_speed_10m,wind_direction_10m,wind_gusts_10m,surface_pressure"
           "&hourly=precipitation_probability,precipitation&forecast_hours=1"
           "&daily=temperature_2m_max,temperature_2m_min&forecast_days=2",
           lat, lon, meteoFrance ? "&models=meteofrance_seamless" : "");
  String c, v;
  if (!telecharger(url, &c, nullptr, true, diag)) return false;
  diag = D_REPONSE;
  if (!jsonValeur(c, "current", "temperature_2m", 0, v)) return false;
  m.temp = lroundf(v.toFloat());
  if (jsonValeur(c, "current", "wind_speed_10m", 0, v))     m.vent    = lroundf(v.toFloat());
  if (jsonValeur(c, "current", "wind_direction_10m", 0, v)) m.ventDir = v.toInt();
  if (jsonValeur(c, "current", "wind_gusts_10m", 0, v))     m.rafale  = lroundf(v.toFloat());
  String alt;
  if (jsonValeur(c, "current", "surface_pressure", 0, v) && jsonValeur(c, "", "elevation", 0, alt))
    m.qnh = calculerQnh(v.toFloat(), alt.toFloat());
  // Meteo-France ne donne pas de pourcentage : on affiche alors les millimetres
  if (jsonValeur(c, "hourly", "precipitation_probability", 0, v)) m.pluie = v.toInt();
  if (jsonValeur(c, "hourly", "precipitation", 0, v)) m.pluieMm = lroundf(v.toFloat() * 10);
  if (jsonValeur(c, "daily", "temperature_2m_min", 1, v)) m.mini = lroundf(v.toFloat());
  if (jsonValeur(c, "daily", "temperature_2m_max", 1, v)) m.maxi = lroundf(v.toFloat());
  diag = D_OK;
  return true;
}

// Nombre de jours entre le 01/01/1970 et une date
long joursDepuis1970(int a, int m, int j) {
  if (m <= 2) a--;
  long era = a / 400, yoe = a - era * 400;
  long doy = (153L * (m + (m > 2 ? -3 : 9)) + 2) / 5 + j - 1;
  return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

// --- Source 2 : MET Norway. La reponse pese environ 40 Ko : elle est lue au fil
// de l'eau, echeance par echeance, sans jamais etre gardee en entier.
class LecteurMet : public Stream {
public:
  Meteo m;
  bool trouve = false;
  explicit LecteurMet(time_t t) : maintenant(t) {
    struct tm d;
    time_t dem = t + 86400;
    localtime_r(&dem, &d);
    jourDemain = d.tm_yday;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  size_t write(uint8_t ch) override {
    static const char MOTIF[] = "{\"time\":\"";
    if (n < sizeof(b) - 1) b[n++] = (char)ch;
    k = ((char)ch == MOTIF[k]) ? k + 1 : ((char)ch == MOTIF[0] ? 1 : 0);
    if (!MOTIF[k]) { traiter(); n = 0; k = 0; debut = true; }
    return 1;
  }
  size_t write(const uint8_t* p, size_t t) override {
    for (size_t i = 0; i < t; i++) write(p[i]);
    return t;
  }
  void finir() { traiter(); }
private:
  time_t maintenant;
  int jourDemain;
  char b[1000];
  size_t n = 0;
  int k = 0;
  bool debut = false;
  float tMin = 999, tMax = -999, altitude = 0;
  bool nombre(const char* depuis, const char* cle, float& r) {
    const char* p = depuis ? strstr(depuis, cle) : nullptr;
    if (!p) return false;
    r = strtof(p + strlen(cle), nullptr);
    return true;
  }
  void traiter() {                           // b = "2027-01-01T12:00:00Z","data":{...
    b[n] = 0;
    int a, mo, j, h;
    float t, x;
    if (!debut) {                            // en-tete : "coordinates":[lon,lat,altitude]
      const char* p = strstr(b, "\"coordinates\":[");
      for (int i = 0; p && i < 2; i++) { p = strchr(p, ','); if (p) p++; }
      if (p) altitude = strtof(p, nullptr);
    }
    if (!debut || sscanf(b, "%d-%d-%dT%d", &a, &mo, &j, &h) != 4) return;
    if (!nombre(b, "\"air_temperature\":", t)) return;
    time_t quand = (time_t)joursDepuis1970(a, mo, j) * 86400 + h * 3600;
    if (!trouve || quand <= maintenant) {    // echeance la plus proche d'aujourd'hui
      trouve = true;
      m.temp = lroundf(t);
      if (nombre(b, "\"wind_speed\":", x)) m.vent = lroundf(x * 3.6f);      // m/s -> km/h
      if (nombre(b, "\"wind_from_direction\":", x)) m.ventDir = lroundf(x);
      if (nombre(b, "\"air_pressure_at_sea_level\":", x)) {   // mer -> sol -> QNH
        float g = 0.0065f * altitude;
        m.qnh = calculerQnh(x * powf(1 - g / (t + g + 273.15f), 5.257f), altitude);
      }
      if (nombre(strstr(b, "\"next_1_hours\""), "\"precipitation_amount\":", x)) m.pluieMm = lroundf(x * 10);
    }
    struct tm d;
    localtime_r(&quand, &d);
    if (d.tm_yday == jourDemain) {
      tMin = min(tMin, t); tMax = max(tMax, t);
      m.mini = lroundf(tMin); m.maxi = lroundf(tMax);
    }
  }
};

bool lireMetNorway(double lat, double lon, Meteo& m, int& diag) {
  time_t t = time(nullptr);
  if (t < 1700000000) { diag = D_ATTENTE; return false; }   // heure pas encore recue
  char url[120];
  snprintf(url, sizeof(url), "api.met.no/weatherapi/locationforecast/2.0/compact?lat=%.4f&lon=%.4f", lat, lon);
  std::unique_ptr<LecteurMet> l(new LecteurMet(t));
  if (!telecharger(url, nullptr, l.get(), false, diag)) return false;
  l->finir();
  diag = l->trouve ? D_OK : D_REPONSE;
  m = l->m;
  return l->trouve;
}

// Met a jour la meteo avec la source choisie. Apres deux echecs de suite, une
// source de secours prend le relais jusqu'au retour de la premiere.
bool majMeteo(double lat, double lon, int source) {
  static int echecs = 0;
  Meteo m;
  int diag = D_ATTENTE, src = source;
  bool ok = source == 2 ? lireMetNorway(lat, lon, m, diag) : lireOpenMeteo(lat, lon, source == 1, m, diag);
  echecs = ok ? 0 : echecs + 1;
  if (!ok && echecs >= 2) {
    int diag2;
    src = source == 2 ? 0 : 2;
    m = Meteo();
    ok = src == 2 ? lireMetNorway(lat, lon, m, diag2) : lireOpenMeteo(lat, lon, false, m, diag2);
    if (ok) diag = D_OK;
  }
  diagMeteo = diag;
  if (!ok) return false;
  srcMeteo = src;
  xSemaphoreTake(verrou, portMAX_DELAY);
  if (lat == pLat && lon == pLon) {          // commune inchangee entre-temps
    meteo.temp = m.temp; meteo.pluie = m.pluie; meteo.pluieMm = m.pluieMm;
    meteo.mini = m.mini; meteo.maxi = m.maxi;
    meteo.vent = m.vent; meteo.ventDir = m.ventDir; meteo.rafale = m.rafale;
    meteo.qnh = m.qnh;
    meteo.t = millis(); meteo.ok = true;
  }
  xSemaphoreGive(verrou);
  Serial.printf("[Meteo] source %d : %d C, pluie %d %% / %d dixiemes de mm, demain %d/%d C, vent %d deg %d km/h, QNH %d\n",
                src, m.temp, m.pluie, m.pluieMm, m.mini, m.maxi, m.ventDir, m.vent, m.qnh);
  return true;
}

// Qualite de l'air : indice europeen (Open-Meteo, donnees Copernicus)
bool majAir(double lat, double lon) {
  char url[150];
  snprintf(url, sizeof(url), "air-quality-api.open-meteo.com/v1/air-quality?latitude=%.4f&longitude=%.4f"
           "&timezone=auto&current=european_aqi", lat, lon);
  String c, v;
  int diag;
  bool ok = telecharger(url, &c, nullptr, true, diag);
  if (ok && !jsonValeur(c, "current", "european_aqi", 0, v)) { ok = false; diag = D_REPONSE; }
  diagAir = diag;
  if (!ok) return false;
  xSemaphoreTake(verrou, portMAX_DELAY);
  if (lat == pLat && lon == pLon) { meteo.air = v.toInt(); meteo.tAir = millis(); meteo.airOk = true; }
  xSemaphoreGive(verrou);
  return true;
}

// Couleur EDF Tempo de demain (option de contrat EDF : bleu, blanc, rouge).
bool majTempo() {
  String c, v;
  int diag;
  if (!telecharger("www.calendrier-tempo.fr/api/tomorrow", &c, nullptr, false, diag)) return false;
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
  uint32_t tEssai = 0, attente = 0, tMeteo = 0, attMeteo = 0, tAir = 0, attAir = 0, tTempo = 0, attTempo = 0;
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
          demandeClin = true;
          demandeNtp = true; attMeteo = attAir = attTempo = 0;
        } else {
          wEssai = 3; wEtat = NET_ECHEC;       // l'ancien WiFi est conserve
          attente = 0;
        }
      } else if (o.op == O_OUBLI) {
        enregistrerWifi("", "");
        WiFi.disconnect();
        wEtat = NET_AUCUN; wEssai = 0;
      } else if (o.op == O_METEO) {
        attMeteo = attAir = attTempo = 0;
      }
    }

    xSemaphoreTake(verrou, portMAX_DELAY);
    strcpy(ssid, wSsid); strcpy(pass, wPass);
    double lat = pLat, lon = pLon;
    int infos = pInfos, source = pSource;
    xSemaphoreGive(verrou);
    if (lat > 90) diagMeteo = diagAir = D_COMMUNE;
    else if (diagMeteo == D_COMMUNE) diagMeteo = diagAir = D_ATTENTE;
    if (!ssid[0]) { wEtat = NET_AUCUN; continue; }

    if (WiFi.status() != WL_CONNECTED) {
      if (millis() - tEssai >= attente) {
        wEtat = NET_CONNEXION;
        if (connecter(ssid, pass)) {
          wEtat = NET_OK; attente = 0;
          demandeNtp = true; attMeteo = attAir = attTempo = 0;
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

    // 0x18E = temperature, pluie, demain, vent, QNH
    if (lat <= 90 && (infos & 0x18E) && millis() - tMeteo >= attMeteo) {
      bool ok = majMeteo(lat, lon, source);
      tMeteo = millis();
      attMeteo = ok ? (srcMeteo == 2 ? 1800000UL : 900000UL)   // 30 min (MET), 15 min (autres)
                    : (diagMeteo == D_ATTENTE ? 10000UL : 60000UL);   // 1 min apres un echec
    }
    if (lat <= 90 && (infos & 0x20) && millis() - tAir >= attAir) {
      bool ok = majAir(lat, lon);
      tAir = millis();
      attAir = ok ? 1800000UL : 180000UL;    // 30 min, ou 3 min apres un echec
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
  Meteo m = meteo;
  xSemaphoreGive(verrou);
  bool co = WiFi.status() == WL_CONNECTED;
  char b[LG_MSG];
  snprintf(b, sizeof(b),
           "v=%d\nwifi=%d\nssid=%s\nip=%s\nrssi=%d\nerr=%s\nessai=%d\nscan=%d\n"
           "cfg=%d\ncfgseq=%d\nntp=%d\nup=%lu\nram=%lu\nbloc=%lu\nmeteo=%ld\n"
           "md=%d\nmc=%d\nms=%d\nad=%d\nmes=%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n",
           VERSION_PROG, (int)wEtat, ssid, co ? WiFi.localIP().toString().c_str() : "",
           co ? (int)WiFi.RSSI() : 0, err, (int)wEssai, (int)nScan, (int)cfgRes, (int)cfgSeq,
           time(nullptr) > 1700000000 ? 1 : 0, (unsigned long)(esp_timer_get_time() / 1000000),
           (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMaxAllocHeap(), age,
           (int)diagMeteo, (int)codeMeteo, (int)srcMeteo, (int)diagAir,
           m.ok ? m.temp : RIEN, m.ok ? m.pluie : RIEN, m.ok ? m.pluieMm : RIEN, m.ok ? m.mini : RIEN,
           m.ok ? m.maxi : RIEN, m.ok ? m.ventDir : RIEN, m.ok ? m.vent : RIEN, m.ok ? m.rafale : RIEN,
           m.airOk ? m.air : RIEN, m.ok ? m.qnh : RIEN);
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
      debutTour = true;
      demandeClin = true;                    // retour visuel sur les LED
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
int      derniereSec = -1;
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

// Lever et coucher du soleil, calcules sur place : aucun besoin d'Internet.
// Precision : environ une minute. false si le soleil ne se leve ou ne se couche pas.
bool calculerSoleil(const struct tm& t, double lat, double lon, char* lever, char* coucher) {
  const double R = M_PI / 180;
  long j70 = joursDepuis1970(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
  double n = (double)(j70 - 10957) - lon / 360;          // jours depuis le 01/01/2000 midi
  double M = fmod(357.5291 + 0.98560028 * n, 360) * R;   // anomalie moyenne
  double L = M + (1.9148 * sin(M) + 0.02 * sin(2 * M) + 0.0003 * sin(3 * M) + 282.9372) * R;
  double midi = n + 0.0053 * sin(M) - 0.0069 * sin(2 * L);
  double d = asin(sin(L) * sin(23.4397 * R));            // declinaison
  double c = (sin(-0.833 * R) - sin(lat * R) * sin(d)) / (cos(lat * R) * cos(d));
  if (c < -1 || c > 1) return false;
  double demi = acos(c) / (2 * M_PI);
  for (int i = 0; i < 2; i++) {
    time_t x = (time_t)((midi + (i ? demi : -demi) + 10957.5) * 86400 + 30);
    struct tm h;
    localtime_r(&x, &h);
    strftime(i ? coucher : lever, 6, "%H:%M", &h);
  }
  return true;
}

// Direction d'ou vient le vent, en huit secteurs (O = ouest)
const char* texteVent(int degres) {
  static const char* const ROSE[] = {"N", "NE", "E", "SE", "S", "SO", "O", "NO"};
  return ROSE[((degres % 360 + 360 + 22) / 45) % 8];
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
    case 2:
      if (frais && m.pluie != RIEN) { snprintf(b, n, "Pluie %d%%", m.pluie); return true; }
      if (!frais || m.pluieMm == RIEN) return false;
      if (m.pluieMm == 0) snprintf(b, n, "Pluie 0 mm");
      else snprintf(b, n, "Pluie %d,%d mm", m.pluieMm / 10, m.pluieMm % 10);
      return true;
    case 3:
      frais = frais && m.mini != RIEN && m.maxi != RIEN;
      if (frais) snprintf(b, n, "Demain %d/%d\xB0" "C", m.mini, m.maxi);
      return frais;
    case 4: {
      char l[6], c[6];
      if (regl.lat > 90 || !calculerSoleil(t, regl.lat, regl.lon, l, c)) return false;
      snprintf(b, n, "Soleil %s - %s", l, c);
      return true;
    }
    case 8:
      frais = frais && m.qnh != RIEN;
      if (frais) snprintf(b, n, "QNH %d hPa", m.qnh);
      return frais;
    case 7: {
      if (!frais || m.vent == RIEN || m.ventDir == RIEN) return false;
      float k = regl.noeuds ? 1 / 1.852f : 1;
      int f = lroundf(m.vent * k);
      char raf[16] = "";
      if (regl.rafales && m.rafale != RIEN) snprintf(raf, sizeof(raf), " raf. %d", (int)lroundf(m.rafale * k));
      if (f == 0) snprintf(b, n, "Vent nul");
      else snprintf(b, n, "Vent %s %d%s %s", texteVent(m.ventDir), f, raf, regl.noeuds ? "kt" : "km/h");
      return true;
    }
    case 5: frais = m.airOk && millis() - m.tAir < PERIME;
            if (frais) snprintf(b, n, "Air %s", texteAir(m.air)); return frais;
    case 6: frais = m.tempoOk && millis() - m.tTempo < PERIME;
            if (frais) snprintf(b, n, "EDF Tempo demain : %s", m.tempo); return frais;
  }
  return false;
}

// Version courte de l'information i, a appeler apres texteInfo(). false si elle n'en a
// pas, ou si elle depasse les 32 colonnes : on fait alors defiler le texte complet.
bool texteCourt(int i, char* b, size_t n) {
  xSemaphoreTake(verrou, portMAX_DELAY);
  Meteo m = meteo;
  xSemaphoreGive(verrou);
  switch (i) {
    case 1: snprintf(b, n, "%d\xB0" "C", m.temp); break;
    case 2:
      if (m.pluie != RIEN) snprintf(b, n, "%d%%", m.pluie);
      else if (m.pluieMm == 0) snprintf(b, n, "0 mm");
      else snprintf(b, n, "%d,%d mm", m.pluieMm / 10, m.pluieMm % 10);
      break;
    case 3: snprintf(b, n, "%d/%d\xB0" "C", m.mini, m.maxi); break;
    case 7: {
      float k = regl.noeuds ? 1 / 1.852f : 1;
      int f = lroundf(m.vent * k);
      if (f == 0) snprintf(b, n, "Vent 0");
      else if (regl.rafales && m.rafale != RIEN)
        snprintf(b, n, "%s %d/%d", texteVent(m.ventDir), f, (int)lroundf(m.rafale * k));
      else snprintf(b, n, "%s %d", texteVent(m.ventDir), f);
      break;
    }
    case 8: snprintf(b, n, m.qnh < 1000 ? "%d hPa" : "Q%d", m.qnh); break;
    default: return false;
  }
  return P.getTextColumns(b) <= NB_MATRICES * 8;
}

// Change l'etat de l'affichage et remet son chronometre a zero.
void allerA(Etat e) { etat = e; tEtat = millis(); derniereSec = -1; }

// Montre l'information suivante du carrousel, dans l'ordre choisi par l'utilisateur
// (regl.ordre, la date en tete). Avec des favorites, une place sur deux leur est
// reservee ; chaque groupe garde son ordre. false si aucune n'est disponible.
#define INFO_FIXE_MS 2000                    // duree d'un texte court
bool infoFixe = false;                       // information en cours : fixe ou defilante
bool lancerInfo(const struct tm& t) {
  static int rang[2] = {-1, -1};             // dernier rang montre : autres, favorites
  static bool tourFav = false;
  char b[96];
  int dispo = 0, nFav = 0, nAutres = 0;
  for (int i = 0; i < NB_INFOS; i++) {
    if (!texteInfo(i, t, b, sizeof(b))) continue;
    dispo |= 1 << i;
    if (regl.favoris & (1 << i)) nFav++; else nAutres++;
  }
  if (!dispo) return false;
  if (debutTour) {                           // demarrage ou nouveaux reglages
    debutTour = false;
    rang[0] = rang[1] = -1;
    tourFav = regl.favoris & 1;              // la date passe la premiere
  }
  int groupe = 0;
  if (nFav > 0 && nFav < nAutres) {          // sinon les favorites ne gagneraient rien
    groupe = tourFav ? 1 : 0;
    dispo &= tourFav ? regl.favoris : ~regl.favoris;
    tourFav = !tourFav;
  }
  int choix = -1;
  for (int k = 1; k <= NB_INFOS && choix < 0; k++) {   // suivante disponible, en boucle
    int p = (rang[groupe] + k) % NB_INFOS;
    if (dispo & (1 << (regl.ordre[p] - '0'))) { choix = regl.ordre[p] - '0'; rang[groupe] = p; }
  }
  if (choix < 0 || !texteInfo(choix, t, b, sizeof(b))) return false;   // perimee a l'instant
  char c[24];
  infoFixe = regl.court && texteCourt(choix, c, sizeof(c));
  if (infoFixe) afficherFixe(c); else defiler(b);
  allerA(INFO);
  return true;
}

// Confirmation visuelle d'un enregistrement : la premiere colonne de LED, tout a
// gauche, clignote deux fois. Un defilement en cours laisse d'abord place a l'heure.
#define CLIN_COLONNE (NB_MATRICES * 8 - 1)   // 0 = tout a droite
#define CLIN_MS 250
void gererClignotement() {
  static uint32_t t0;
  static uint8_t avant;
  MD_MAX72XX* g = P.getGraphicObject();
  if (demandeClin && etat != INTRO && etat != CODE) {
    demandeClin = false;
    if (etat == INFO || (etat == ATTENTE && derniereSec == 1)) {
      P.displayClear();
      allerA(etat == INFO ? HEURE : ATTENTE);
    }
    clinPas = 0; t0 = millis();
    return;                                  // l'affichage est redessine au tour suivant
  }
  if (clinPas < 0) return;
  int pas = (millis() - t0) / CLIN_MS;       // 0 allume, 1 eteint, 2 allume, 3 fin
  if (pas == 0 || pas == 2) {
    uint8_t c = g->getColumn(CLIN_COLONNE);
    if (c != 0xFF) { avant = c; g->setColumn(CLIN_COLONNE, 0xFF); }
  } else if (pas != clinPas) {
    g->setColumn(CLIN_COLONNE, avant);
  }
  clinPas = pas >= 3 ? -1 : pas;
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
      if (code < 0) { codeVu = -1; allerA(heureOk ? HEURE : ATTENTE); }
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
      if (depuis >= (uint32_t)regl.duree * 1000) {
        bool nuit = dansPlage(t.tm_hour * 60 + t.tm_min, regl.nuit, regl.aube);
        // Rien a montrer : on attend un nouveau delai sans toucher a l'heure affichee
        if ((nuit && regl.nuitSeule) || !lancerInfo(t)) tEtat = millis();
      }
      break;

    case INFO:
      if (infoFixe ? depuis >= INFO_FIXE_MS : P.displayAnimate()) {
        P.displayClear();
        allerA(HEURE);                       // texte montre en entier, retour a l'heure
      }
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
    ArduinoOTA.onError([](ota_error_t) { allerA(HEURE); });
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
  if (cfg.length() && cfg.indexOf("\nfav=") < 0) {
    // Reglages d'une version 22 ou anterieure : on garde tout, on ajoute le vent et
    // la pression, et on adopte le nouveau rythme (l'ancien etait de 30 s).
    regl.infos |= 0x180;
    regl.duree = 8;
    prefs.putString("cfg", reglagesEnTexte(true));
    Serial.println("[Cfg] Reglages d'une ancienne version adaptes");
  }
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
  gererClignotement();
  gererOta();
  delay(2);
}
