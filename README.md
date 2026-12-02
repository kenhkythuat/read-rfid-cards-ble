# Đầu đọc RFID qua BLE trên ESP32-WROOM-32UE

Firmware dùng ESP-IDF 5.3.1, target `esp32` và chế độ `RFID BLE Sender Mode` mặc định. Module MFRC522 đọc UID 4, 7 hoặc 10 byte của thẻ ISO/IEC 14443A.

| Tín hiệu | GPIO ESP32 | Kết nối |
| --- | --- | --- |
| SDA/CS | 5 | Chân SDA (chip select trong chế độ SPI) của RC522 |
| SCK | 18 | Xung clock SPI của RC522 |
| MOSI | 23 | MOSI của RC522 |
| MISO | 19 | MISO của RC522 |
| IRQ | 17 | Đầu vào. Firmware đọc trạng thái RC522 qua SPI. |
| RST | 22 | Reset RC522 |
| Gate MOSFET P | 4 | Kéo sẵn lên 3,3 V. Mức 0 bật nguồn, mức 1 nhả chân để tắt nguồn. |
| Nút wake-up | 27 | Kéo lên 3,3 V, nút nhấn kéo xuống GND |
| BAT_ADC | 34 | Điểm giữa R1 = 330 kΩ từ BAT+ và R2 = 100 kΩ xuống GND |

ADC lấy trung bình 32 mẫu và dùng hiệu chuẩn line fitting của ESP-IDF. Điện áp pin tính bằng `V_BAT = V_GPIO34 × 4,3`. Phần trăm pin là ước tính tuyến tính với giả định một cell Li-ion, từ 0% tại 3.000 mV đến 100% tại 4.200 mV. Hai ngưỡng có thể chỉnh trong `main/ibeacon_demo.c`. Với bộ chia trở 330 kΩ/100 kΩ, đối chiếu kết quả với đồng hồ đo trên mạch. Tụ gốm 100 nF từ BAT_ADC xuống GND có thể giúp ổn định số đo. [Hướng dẫn hiệu chuẩn ADC của Espressif](https://docs.espressif.com/projects/esp-idf/en/v5.3.1/esp32/api-reference/peripherals/adc_calibration.html)

## Luồng thức, quét thẻ và ngủ

1. Khi cấp nguồn hoặc GPIO27 đánh thức thiết bị, ESP32 đo pin một lần và phát sự kiện `WAKE` trong khoảng **2 giây**.
2. ESP32 chuyển sang quảng bá cho phép kết nối GATT. RC522 quét liên tục để tìm thẻ đầu tiên. Hạn tìm thẻ là **60 giây tính từ khi bắt đầu phiên RFID/BLE**, bao gồm đợt phát `WAKE`. Gateway có thể đọc trạng thái `SEARCHING` trong thời gian này.
3. Sau khi tìm được thẻ, ESP32 tiếp tục thức và lấy mẫu RFID **mỗi 5 giây**. Mỗi lần lấy mẫu có thời hạn 750 ms và RC522 được tắt nguồn giữa các mẫu. Gateway có thể gửi yêu cầu đọc GATT bất kỳ lúc nào trong giai đoạn này để lấy **kết quả mẫu gần nhất**.
4. Một hoặc hai lần hụt liên tiếp trả trạng thái `CHECKING_REMOVAL`, kèm UID đọc thành công gần nhất. Một lần đọc thành công đặt lại số lần hụt về 0. Nếu UID mới khác UID trước, kết quả cập nhật sang UID mới.
5. Hết 60 giây mà chưa gặp thẻ, hụt đủ **3 lần liên tiếp** sau khi đã gặp thẻ, hoặc gặp lỗi khởi tạo/điều khiển RC522 thì ESP32 ngắt kết nối GATT và phát sự kiện `SLEEP` trong khoảng **2 giây**. Sau đó ESP32 tắt BLE, đợi GPIO27 được nhả và vào deep sleep.

Một phiên xử lý một UID tại mỗi mẫu. Mẫu hụt là lần quét chạy được nhưng hết thời hạn và chưa chọn được thẻ. Lỗi khởi tạo hoặc điều khiển RC522 có mã riêng.

## Cài Wi-Fi từ điện thoại

1. Đợi ESP32 vào deep sleep. Nhấn và nhả nút GPIO27 một lần để đánh thức.
2. Ngay sau khi nhả lần đánh thức, nhấn và nhả thêm **ít nhất ba lần**. Từ lần nhấn thêm thứ tư trở đi, **giữ GPIO27 ở mức `0` đủ 5 giây** để vào chế độ cài Wi-Fi. Lần đánh thức được tính riêng.
3. Mở serial monitor 115200 baud để xem dòng `WIFI_SETUP: Setup Wi-Fi SSID=... password=...`. Kết nối điện thoại vào mạng `RFID-SETUP-xxxxxx` với mật khẩu mặc định `123456789`.
4. Giữ kết nối nếu điện thoại báo mạng này không có Internet. Mở `http://192.168.4.1`, nhập tên mạng Wi-Fi 2,4 GHz và mật khẩu, rồi chọn **Kết nối và lưu**.

Firmware nhận các lần nhấn trong **9 giây đầu** sau khi GPIO27 đánh thức ESP32. Lần giữ hợp lệ có thể tiếp tục qua mốc 9 giây. Serial monitor in `Button pressed GPIO27=0 presses=...` và `Button released GPIO27=1 presses=...` sau khi chống dội. Khi đủ điều kiện, log hiển thị `Wi-Fi setup hold confirmed`. Nếu chỉ nhấn để đánh thức, phiên BLE bắt đầu khi hết cửa sổ 9 giây.

ESP32 thử kết nối Wi-Fi và chỉ ghi cấu hình vào NVS sau khi nhận được IP. Nếu thử sai, có thể nhập lại trong khoảng 3 phút kể từ khi mở trang cài đặt. Nếu điện thoại mất kết nối do ESP32 đổi kênh khi thử mạng, kết nối lại vào `RFID-SETUP-xxxxxx` rồi mở lại trang. Sau khi lưu thành công, trang hiển thị kết quả trong khoảng 12 giây rồi ESP32 tắt Wi-Fi và trở về deep sleep. Log serial chỉ in mật khẩu của mạng cài đặt.

## Hợp đồng BLE cho gateway

| Thông tin | Giá trị |
| --- | --- |
| Địa chỉ BLE | MAC public của đầu đọc. Dùng MAC để phân biệt nhiều đầu đọc. |
| Service UUID | `97d2a860-e4c3-4f85-a923-8a70e87a5701` |
| Characteristic trạng thái | `97d2a860-e4c3-4f85-a923-8a70e87a5702`, thuộc tính **Read** |
| Sự kiện chủ động | **Service Data – 128-bit UUID**, AD type `0x21`, dùng Service UUID trên |
| Quảng bá cho kết nối | **Complete List of 128-bit Service UUIDs**, AD type `0x07`, có Service UUID trên |
| Phiên bản payload | `0x01` |

Firmware phát quảng bá theo Service UUID cho luồng này. Gateway đang dùng bộ giải mã iBeacon UUID/Major/Minor cần chuyển sang bộ giải mã bên dưới.

### Gateway quét và gọi đầu đọc

1. Quét BLE để nhận hai sự kiện `WAKE` và `SLEEP`. Nếu scanner có tùy chọn lọc trùng theo MAC, tắt bộ lọc này để hai sự kiện cùng MAC đều đến ứng dụng. Trong một đợt phát có nhiều bản sao. Gộp theo **MAC + session + loại gói** trong thời gian ngắn. Session là mã 16 bit tạo mỗi lần thức nên có thể trùng giữa các phiên cách xa nhau.
2. Khi nhận `WAKE`, tiếp tục quét tới khi thấy quảng bá **cho phép kết nối** chứa Service UUID. Kết nối vào cùng MAC. Gateway cũng có thể dùng quảng bá cho phép kết nối nếu bỏ lỡ gói `WAKE`. Đầu đọc phục vụ một kết nối tại một thời điểm. GATT Read hiện dùng quyền đọc thông thường, không yêu cầu ghép cặp. Nếu mất kết nối khi phiên vẫn mở, gateway có thể tìm lại quảng bá kết nối của MAC đó.
3. Discover service và characteristic theo UUID, rồi gọi **GATT Read** trên characteristic trạng thái. Lệnh gọi không có payload. ESP32 trả một gói `STATUS` chứa trạng thái mới nhất, không đợi quét RFID thêm. Gateway có thể đọc nhiều lần trên cùng kết nối. Poll khoảng 5 giây là đủ để theo dõi các lần lấy mẫu.
4. Khi bị ngắt kết nối, tiếp tục quét hoặc duy trì quét song song nếu nền tảng hỗ trợ để bắt gói `SLEEP`. Đây là gói quảng bá nên bên phát không nhận xác nhận đã giao. Nếu gateway bỏ lỡ, ghi nhận mất kết nối hoặc chưa rõ lý do ngủ, thay vì tự suy ra thẻ đã tháo.

### Chạy gateway thử bằng Python

Mở PowerShell ở thư mục dự án trên máy có Bluetooth BLE, rồi chạy.

```powershell
python -m pip install bleak
python gateway.py
```

Nhấn nút GPIO27 sau khi script bắt đầu quét. Console hiển thị `WAKE`, các phản hồi `STATUS` đọc qua GATT mỗi 5 giây và `SLEEP`. Dùng `Ctrl+C` để dừng.

- `python gateway.py --address 24:6F:28:12:34:56` chỉ theo dõi một đầu đọc. Thay địa chỉ mẫu bằng địa chỉ BLE thật.
- `python gateway.py --interval 2` đọc GATT mỗi 2 giây. Chu kỳ lấy mẫu RFID trên ESP32 vẫn là 5 giây.
- `python gateway.py --decode "01 03 04 03 A7 D2 10 24 5E 00"` giải mã payload từ log mà không cần Bluetooth. Có thể truyền cả 31 byte advertising đã ghép từ hai dòng log.

### Bố cục payload

Payload có header 10 byte. Các số nhiều byte dùng **big-endian**. Với dữ liệu quảng bá thô, trường AD `0x21` gồm 16 byte Service UUID theo thứ tự BLE little-endian, sau đó mới đến payload 10 byte. Nếu API scanner đã tách Service Data theo UUID, dùng trực tiếp phần payload mà API trả cho UUID đó. Phản hồi GATT Read bắt đầu ngay tại byte 0 của bảng.

| Offset | Độ dài | Trường | Giá trị |
| --- | ---: | --- | --- |
| 0 | 1 | Version | `01` |
| 1 | 1 | Type | `01` WAKE, `02` STATUS, `03` SLEEP |
| 2 | 1 | State | `00` SEARCHING, `01` PRESENT, `02` CHECKING_REMOVAL, `03` NO_CARD_TIMEOUT, `04` REMOVED, `05` READER_ERROR |
| 3 | 1 | Misses | 0–3 lần hụt liên tiếp |
| 4 | 2 | Session | Mã phiên, giữ nguyên từ `WAKE` đến `SLEEP` |
| 6 | 2 | Battery mV | Ví dụ `10 36` = 4150 mV = 4,15 V |
| 8 | 1 | Battery % | 0–100, do ESP32 tính sẵn. `FF` là lỗi ADC và điện áp đi kèm là 0. |
| 9 | 1 | UID length | `00`, `04`, `07` hoặc `0A` |
| 10 | 0–10 | UID | Byte UID theo thứ tự đọc được, không đệm thêm |

Gói `WAKE` và `SLEEP` luôn có UID length = 0. Khi cần UID vừa tháo, gateway dùng UID đã đọc qua GATT trước đó của cùng MAC và session. Với `CHECKING_REMOVAL`, UID trong phản hồi là UID đã thấy gần nhất, còn trạng thái đang chờ xác nhận tháo.

| Gói | Payload hex | Kết quả |
| --- | --- | --- |
| WAKE | `01 01 00 00 12 34 10 36 60 00` | Bắt đầu phiên `1234`, pin 4,15 V, 96% |
| STATUS | `01 02 01 00 12 34 10 36 60 04 DE AD BE EF` | Đang có thẻ `DEADBEEF` |
| STATUS | `01 02 02 01 12 34 10 36 60 04 DE AD BE EF` | Hụt 1 lần, UID cuối vẫn là `DEADBEEF` |
| SLEEP | `01 03 03 00 12 34 10 36 60 00` | Hết hạn tìm thẻ đầu tiên |
| SLEEP | `01 03 04 03 12 34 10 36 60 00` | Đã xác nhận tháo thẻ sau 3 lần hụt |

Gói quảng bá thô của ví dụ `WAKE` có 31 byte.

```text
02 01 06 1B 21 01 57 7A E8 70 8A 23 A9 85 4F C3 E4 60 A8 D2 97 01 01 00 00 12 34 10 36 60 00
```

### Bộ giải mã tham khảo cho gateway

Cùng một hàm `decode_rfid` dùng cho payload Service Data và kết quả GATT Read. Hàm `decode_advertisement` dùng khi scanner trả toàn bộ gói quảng bá thô.

```python
from uuid import UUID

SERVICE_UUID = UUID("97d2a860-e4c3-4f85-a923-8a70e87a5701")
STATUS_UUID = UUID("97d2a860-e4c3-4f85-a923-8a70e87a5702")

def decode_rfid(data: bytes) -> dict:
    if len(data) < 10 or data[0] != 1:
        raise ValueError("Unsupported RFID payload")
    uid_len = data[9]
    if uid_len not in (0, 4, 7, 10) or len(data) != 10 + uid_len:
        raise ValueError("Invalid UID length")
    battery_percent = data[8]
    return {
        "type": data[1],
        "state": data[2],
        "misses": data[3],
        "session": int.from_bytes(data[4:6], "big"),
        "battery_mv": int.from_bytes(data[6:8], "big") if battery_percent != 255 else None,
        "battery_percent": battery_percent if battery_percent != 255 else None,
        "uid": data[10:].hex().upper() if uid_len else None,
    }

def decode_advertisement(adv: bytes):
    offset = 0
    service_wire_uuid = SERVICE_UUID.bytes[::-1]
    while offset < len(adv):
        length = adv[offset]
        end = offset + 1 + length
        if length == 0 or end > len(adv):
            return None
        field = adv[offset + 1:end]
        if field[0] == 0x21 and field[1:17] == service_wire_uuid:
            return decode_rfid(field[17:])
        offset = end
    return None
```

Với gateway ESP-IDF Bluedroid, đặt `scan_duplicate = BLE_SCAN_DUPLICATE_DISABLE` nếu tự gộp gói tại ứng dụng. Dùng kết quả quét `scan_rst.ble_adv` cùng `adv_data_len` để lọc quảng bá. Sau khi mở kết nối, tìm characteristic theo Service UUID và Status UUID rồi đọc bằng `esp_ble_gattc_read_char()`. Giải mã `param->read.value` cùng `value_len` trong `ESP_GATTC_READ_CHAR_EVT` khi `status == ESP_GATT_OK`. [GATT Client API ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/v5.3.1/esp32/api-reference/bluetooth/esp_gattc.html)

## Bảng phân vùng OTA 8 MB

Dự án dùng `partitions_ota_8mb.csv` để chuẩn bị chỗ lưu hai bản firmware. Mỗi bản cập nhật có thể ghi vào phân vùng OTA còn lại trong khi phân vùng đang chạy vẫn giữ bản hiện tại.

| Phân vùng | Địa chỉ bắt đầu | Dung lượng |
| --- | --- | ---: |
| `nvs` | `0x9000` | 24 KiB |
| `phy_init` | `0xF000` | 4 KiB |
| `ota_0` | `0x10000` | 4032 KiB |
| `ota_1` | `0x400000` | 4032 KiB |
| `otadata` | `0x7F0000` | 8 KiB |
| `ota_keys` | `0x7F2000` | 24 KiB |

Khi chuyển một thiết bị từ bảng phân vùng cũ, nạp đầy đủ qua USB bằng `idf.py -p COMx flash monitor` để ghi bootloader, bảng phân vùng, dữ liệu OTA ban đầu và firmware vào `ota_0`. NVS vẫn ở `0x9000` với kích thước 24 KiB để giữ dữ liệu cấu hình Wi-Fi khi nạp theo cách này.

## OTA qua GitHub Releases

ESP32 dùng phiên bản `X.Y.Z` trong `version.txt`. Khi gateway gửi `OTA_CHECK` hợp lệ, thiết bị xếp yêu cầu trong RAM, đợi phiên RFID kết thúc, tắt BLE và kết nối Wi-Fi đã lưu. Mức pin tối thiểu là 30% và ADC phải đọc được. Một phiên nhận tối đa một yêu cầu. Thiết bị ghi kết quả vào serial với tag `RFID_OTA`.

### Thiết lập lần đầu qua USB

Nạp đầy đủ bootloader, firmware và bảng phân vùng bằng `idf.py -p COMx flash monitor`. Bản này bật rollback và thêm phân vùng NVS `ota_keys` tại `0x7F2000`, dung lượng 24 KiB. Dữ liệu Wi-Fi ở phân vùng NVS thông thường. Thực hiện tạo và nạp khóa riêng dưới đây sau khi thoát serial monitor.

```powershell
$otaKey = python -c 'import secrets; print(secrets.token_hex(32))'
@('key,type,encoding,value', 'rfid_ota,namespace,,', "gateway_key,data,hex2bin,$otaKey") |
    Set-Content -Encoding ascii .\build\ota_keys.csv
python "$env:IDF_PATH\components\nvs_flash\nvs_partition_generator\nvs_partition_gen.py" generate .\build\ota_keys.csv .\build\ota_keys.bin 0x6000
python -m esptool --chip esp32 -p COMx write_flash 0x7F2000 .\build\ota_keys.bin
```

Giữ giá trị `$otaKey` trong nơi lưu khóa của bạn để nhập vào gateway. Các file khóa trong `build` chỉ dùng để nạp qua USB. File firmware phát hành OTA có thể dùng chung cho các đầu đọc, còn mỗi đầu đọc có thể có khóa riêng. GATT OTA chỉ nhận yêu cầu khi đã nạp khóa.

### Phát hành bản mới

1. Tăng phiên bản trong `version.txt`, ví dụ từ `1.0.0` lên `1.0.1`, rồi chạy `idf.py build`.
2. Tính SHA-256 của chính file `build/READ_RFID_BLE.bin` được đính kèm.
3. Tạo GitHub Release công khai với tag `v1.0.1` trong repo `kenhkythuat/read-rfid-cards-ble`. Đính kèm file `READ_RFID_BLE.bin` và `manifest.json`. Đặt bản phát hành đó làm Latest. [GitHub Release assets](https://docs.github.com/en/repositories/releasing-projects-on-github/linking-to-releases)

```powershell
$ver = (Get-Content .\version.txt -Raw).Trim()
$sha = (Get-FileHash .\build\READ_RFID_BLE.bin -Algorithm SHA256).Hash.ToLowerInvariant()
@{
    project = 'READ_RFID_BLE'
    chip = 'esp32'
    version = $ver
    url = "https://github.com/kenhkythuat/read-rfid-cards-ble/releases/download/v$ver/READ_RFID_BLE.bin"
    sha256 = $sha
} | ConvertTo-Json | Set-Content -Encoding ascii .\build\manifest.json
```

ESP32 đọc `https://github.com/kenhkythuat/read-rfid-cards-ble/releases/latest/download/manifest.json` qua HTTPS. Nó so sánh ba thành phần phiên bản theo số và báo `UP_TO_DATE` với bản bằng hoặc thấp hơn. Với bản mới hơn, ESP32 ghi vào slot OTA còn lại, đối chiếu SHA-256 từ manifest và xác minh ảnh ứng dụng trước khi chọn slot mới. Sau khi khởi động, firmware xác nhận bản mới khi dịch vụ BLE và quảng bá kết nối khởi động thành công. [OTA và rollback ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/v5.3.1/esp32/api-reference/system/ota.html)

### Gateway yêu cầu OTA

```powershell
python gateway.py --address 90:38:0C:6A:96:F6 --ota-check --ota-key-file .\build\ota_keys.csv
```

Thay MAC ví dụ bằng đầu đọc cần cập nhật. Gateway đọc `gateway_key` trực tiếp từ file CSV đã tạo khi nạp khóa và không in giá trị khóa lên terminal. Nếu bỏ tùy chọn `--ota-key-file`, gateway sẽ hỏi khóa 64 ký tự hex bằng chế độ nhập ẩn. Trong lúc ESP32 đang thức, gateway đọc nonce 16 byte tại characteristic `97d2a860-e4c3-4f85-a923-8a70e87a5703`, rồi ghi có phản hồi vào cùng characteristic.

| Trường | Độ dài |
| --- | ---: |
| Phiên bản `01` và opcode `01` | 2 byte |
| Mã yêu cầu, big-endian | 4 byte |
| 14 byte đầu của HMAC-SHA256 trên `nonce || sáu byte lệnh` | 14 byte |

Ví dụ phần lệnh trước HMAC là `01 01 00 00 00 2A`. GATT Write thành công xác nhận yêu cầu đã xếp hàng. Xem serial để phân biệt `UP_TO_DATE`, lỗi và `OTA_READY`. Kết quả kiểm tra được xử lý sau khi phiên RFID kết thúc.

## Build

Trong ESP-IDF terminal, chạy `idf.py build`. Để nạp và xem log, chạy `idf.py -p COMx flash monitor` với cổng COM của ESP32. Dự án có thể chuyển sang chế độ quét iBeacon bằng `iBeacon Receiver Mode` trong menuconfig.

Driver RC522 được đóng gói trong `components/rc522` từ esp-idf-rc522 3.3.1 (Apache-2.0). Bản tích hợp công khai hàm giải phóng driver và sửa đường dọn dẹp khi chưa tạo được tác vụ quét. [Mã nguồn esp-idf-rc522](https://github.com/abobija/esp-idf-rc522)
