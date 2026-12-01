# Gardasoft CC320 Saha Kontrol El Terminali (ESP8266)

Bu proje, endüstriyel görüntü işleme ve kalite kontrol hatlarında kullanılan **Gardasoft CC320** zamanlama kontrolcüsünü sahada bilgisayar kullanmadan kablosuz (Wi-Fi) olarak yönetmek için geliştirilmiş **operatör odaklı el terminali** yazılımıdır.

Genel amaçlı 8 kanal arayüzünden farklı olarak, doğrudan üretim hattındaki bileşenlere (**Atıcı, Işık, Kamera, Tetik Sensörü**) odaklanan sade bir menü yapısına sahiptir.

---

## Özellikler

- **Operatör Odaklı 5 Sekmeli Kontrol Menüsü:**
  - **Genel Ayarlar:** Enkoder modu (`RE0` Kapalı, `RE1` Tek Faz, `RE2` Quadrature), dahili tetik periyodu (`RB1`, `0` ile kapatma) ve canlı enkoder sayacı (`EN` TCP + HTTP yedekli).
  - **Atıcı / Işık / Kamera (`OP1`–`OP8`):** Her bileşen için ayrı çıkış kanalı (`OP`) atama, gecikme (`DL`), puls genişliği (`PL`), çalışma modu değiştirme ve tek tuşla test tetiği (`0` veya `#`).
  - **Tetik Sensörü (`IP1`–`IP8`):** Sensör girişi seçimi, `RI` komutu ile canlı giriş durumu (`AKTIF (1)` / `PASIF (0)`) + yükselen kenar tetik sayacı ve `MP` ile sensör test tetiği.
- **Otomatik Zaman / Enkoder Birim Yönetimi:**
  - Kanal moduna göre (`Pulse TT`, `Pulse ET`, `Pulse EE`, `Pulse TE`) gecikme ve puls değerlerinin **milisaniye (`ms`)** mi yoksa **enkoder palsi (`p`)** mi olduğunu otomatik algılar ve CC320'ye doğru formatta (`RT`) gönderir.
  - Genel Ayarlar'dan enkoder açılmadan enkoder moduna geçişi uyarı ile engeller.
- **Canlı Durum Göstergesi ve Kısmi Ekran Güncellemesi:**
  - IP seçim ekranından itibaren tüm ekranların sağ üst köşesinde canlı **Wi-Fi sinyal gücü (dBm)** ve **Gardasoft bağlantı kutusu (`[G]`)** bulunur.
  - Wi-Fi koptuğunda dBm alanı üstü çizili gösterilir; Gardasoft bağlantısı koptuğunda (yanıt takipli 5 sn `VR` heartbeat ile algılanır) `[G]` kutusu dolu halden boş çerçeveye geçer.
  - Sabit menüler yalnızca tuş basıldığında tam ekran yenilenir; sağ üst durum göstergesi ise yalnızca değer değiştiğinde `u8g2.updateDisplayArea()` ile kısmi olarak güncellenir.
- **Kalıcı Hafıza ve Kolay Kurulum:**
  - Yapılan tüm ayar değişikliklerinden sonra otomatik `AW` komutu ile CC320 EEPROM kaydı yapılır.
  - Son 3 CC320 IP adresi ve Atıcı/Işık/Kamera/Sensör kanal atamaları LittleFS (`/config.json`) üzerinde saklanır.
  - WiFiManager (`GARDASOFT_AP`) portalı ile kod değiştirmeden sahada istenilen kablosuz ağa bağlanılır.

---

## Donanım Bileşenleri

| Parça | Model / Açıklama |
|---|---|
| **Mikrodenetleyici** | ESP8266 (WeMos D1 Mini / NodeMCU) |
| **Ekran** | 1.3" I2C SH1106 OLED (128x64) |
| **Tuş Takımı** | 4x4 Matris Membran Keypad |
| **I/O Genişletici** | PCF8574 I2C Expander (`0x20`) |
| **Hedef Cihaz** | Gardasoft CC320 Timing Controller (TCP Port 30313 / HTTP Port 80) |

---

## Bağlantı Şeması (I2C Pinout)

| ESP8266 Pin | SH1106 OLED | PCF8574 (Keypad) | Açıklama |
|---|---|---|---|
| **3V3 / 5V** | VCC | VCC | Güç Beslemesi |
| **GND** | GND | GND | Toprak |
| **D2 (GPIO4)** | SDA | SDA | Ortak I2C Veri |
| **D1 (GPIO5)** | SCL | SCL | Ortak I2C Saat |

---

## Tuş Takımı Kullanımı

| Tuş | Görev |
|---|---|
| `2` / `8` | Menüde Yukarı / Aşağı |
| `#` | Seç / Onayla / Kaydet |
| `*` | Geri / İptal / Sil |
| `0` | Hızlı Test Tetiği (Atıcı, Işık, Kamera, Sensör ekranlarında) |
| `A` | Sayı/IP girişinde Nokta (`.`), Sensör Canlı ekranında Sayacı Sıfırla |
| `0`–`9` | Rakam girişi |

---

## Gerekli Arduino Kütüphaneleri

- **ESP8266WiFi** (ESP8266 Board Package)
- **WiFiManager** *(tzapu)*
- **U8g2** *(oliver)*
- **ArduinoJson** *(Benoît Blanchon, v6.x)*
- **LittleFS** ve **Wire** (ESP8266 çekirdeği ile dahili)

---

## Kurulum ve Kullanım

1. `gardasoft_espd1mini/gardasoft_espd1mini.ino` dosyasını Arduino IDE ile açın.
2. Kart olarak **LOLIN(WEMOS) D1 R2 & mini** (veya NodeMCU 1.0) seçip yükleyin.
3. İlk açılışta kayıtlı Wi-Fi yoksa `GARDASOFT_AP` ağına bağlanıp `192.168.4.1` üzerinden yerel ağı kaydedin.
4. IP seçim ekranından CC320 IP adresini seçin veya girin.
5. Bağlantı sağlandığında cihaz bilgi ekranı (Seri No, Donanım, Yazılım, IP) açılır; `#` ile **Kontrol Menüsü**ne geçilir.

---

## Lisans

Bu proje MIT Lisansı ile paylaşılmıştır.
