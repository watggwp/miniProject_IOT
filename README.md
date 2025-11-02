# ⚙️ ไฟล์ที่จำเป็น (Required Files)

| หมวดหมู่ | รายละเอียด | ลิงก์ดาวน์โหลด |
|------------|-------------|-----------------|
| 🧾 สไลด์นำเสนอ | สรุปเนื้อหาการออกแบบระบบ, วงจร, ฟังก์ชันหลัก | [เปิดดูสไลด์](https://drive.google.com/file/d/14NCvI4sUWHhkgHvN84JZLkOL8gsYt0H_/view?usp=sharing) |
| 🌐 ไฟล์เว็บ + API | โค้ดหน้าเว็บแดชบอร์ด, PHP API ที่เชื่อม Firebase, ระบบ OTA | [ดาวน์โหลดเว็บ + API](https://drive.google.com/file/d/17wKJ7_ilTtufrLuT3M8oEqra3XgOOPqf/view?usp=sharing) |
| 💻 โค้ดฝั่งไมโครคอนโทรลเลอร์ | โค้ดในไฟล์ `.ino` (ESP8266 + ACS712 + MQTT + OTA) | ดูได้ใน repo ปัจจุบัน |

---

# ⚡️ Smart Energy Monitor (ESP8266 + ACS712 + MQTT + OTA)

โครงการนี้เป็น **มินิโปรเจกต์ IoT** สำหรับตรวจวัดกระแสไฟฟ้าแบบเรียลไทม์โดยใช้โมดูล **ACS712**  
สามารถ **เปิด/ปิดรีเลย์จากเว็บหรือ MQTT**, แสดงค่ากระแส/พลังงานบน **LCD**,  
และส่งข้อมูลไปยัง **PHP Dashboard / Firebase / Discord** ได้แบบอัตโนมัติ

---

## 🧩 คุณสมบัติหลัก (Main Features)

- 🔌 **วัดกระแสไฟ (AC/DC)** ด้วยเซนเซอร์ ACS712-20A  
- 📟 แสดงสถานะและค่ากระแสแบบเรียลไทม์บนจอ **LCD I2C**
- ☁️ ส่งข้อมูลผ่าน **MQTT (broker.emqx.io)** และบันทึกเข้า **PHP Server**
- 🔁 **Relay Control** (Active-LOW) สั่งเปิด/ปิดจาก MQTT หรือเว็บแดชบอร์ด
- 🕒 **NTP Time Sync** แสดงเวลา Timestamp แม่นยำ
- 🌐 **WiFiManager** ตั้งค่า Wi-Fi ผ่านหน้าเว็บ Portal ได้
- 🔄 **OTA Update ผ่าน MQTT URL** (ESP8266httpUpdate)
- 🔔 แจ้งเตือนเหตุการณ์ผ่าน **Discord Webhook**
- 🛠️ ระบบ **Watchdog** ตรวจ Wi-Fi และ MQTT หลุด → รีบูตอัตโนมัติ

---

## 🧠 การทำงานของระบบ

1. **ESP8266** เริ่มทำงาน → เปิด WiFiManager หากยังไม่มี Wi-Fi  
2. เมื่อเชื่อมต่อสำเร็จ → ซิงค์เวลา NTP → ต่อ **MQTT Broker (broker.emqx.io)**  
3. อ่านค่ากระแสจาก **ACS712 (ขา A0)** ทุก ๆ 5 วินาที  
4. คำนวณค่า **RMS** และ **Apparent Power (VA)**  
5. แสดงค่าบน LCD และส่งข้อมูล JSON ไปยัง:
   - MQTT Topic: `moodeng`
   - PHP API: `mqtt_to_firebase.php`
6. รองรับคำสั่งจาก MQTT:
   ```json
   {"relay":"ON"}      // เปิดรีเลย์
   {"relay":"OFF"}     // ปิดรีเลย์
   {"cmd":"REBOOT"}    // รีบูตบอร์ด
   {"cmd":"OTA","url":"https://.../firmware.bin"} // OTA อัปเดตเฟิร์มแวร์
