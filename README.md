# SmartFarm Firmware

Repository riêng cho firmware SmartFarm. Backend không compile firmware trong runtime; GitHub Actions tạo artifact và GitHub Release quản lý version.

## Thành phần

| Folder | Dùng cho | Cách nạp |
|---|---|---|
| `bootstrap` | Điền Wi-Fi, lưu Enrollment ID/Bootstrap Token, gửi handshake | USB bằng Arduino IDE/PlatformIO |
| `ota` | ESP32 Gateway runtime, MQTT, Node Registry, nhận OTA | USB lần đầu; OTA sau Activation |
| `arduino-nano-node` | Arduino Nano Node, Node ID, LoRa và cảm biến | USB bằng Arduino IDE/PlatformIO |

## Bootstrap ESP32

### Nạp lần đầu qua USB

1. Mở sketch `bootstrap` trong Arduino IDE. Chọn ESP32-C3, đúng cổng COM,
   bật **USB CDC On Boot**, chọn Flash Size 4 MB và nạp với
   `bootstrap/partitions.csv` đi kèm.
2. Mở Serial Monitor ở **115200 baud**, chọn kết thúc dòng **Newline**.
   Gõ `HELP` để xem lệnh và `STATUS` để lấy MAC nếu SmartFarm yêu cầu
   đăng ký gateway trước.
3. Gửi từng lệnh sau. Địa chỉ backend phải truy cập được từ Wi-Fi của gateway.

   ```text
   WIFI|<ssid>|<password>
   BACKEND|http://<backend-host>:<port>
   BACKEND?
   ```

4. Khởi động lại để áp dụng Wi-Fi. Bootstrap thử auto-enrollment khi đã kết
   nối. Dùng `START_ENROLL` để thử lại ngay. Theo dõi `ENROLLMENT_OK`,
   `RUNTIME_CONFIG_OK` và `MQTT_CONNECTED`. Nếu SmartFarm cấp enrollment ID
   và token, dùng `ENROLL|<base-url>|<id>|<token>` thay cho `BACKEND|...`.
   Bootstrap ưu tiên handshake khi có token. Khi Wi-Fi đã kết nối, có thể
   dùng `ENROLL_VERIFY` để thử handshake ngay.
5. Trong SmartFarm, gửi lệnh cập nhật cho gateway với bản **OTA Runtime**
   đã được duyệt. Artifact gửi qua OTA là file app `.bin`
   (`smartfarm-gateway-ota-<tag>.bin` hoặc `ota.ino.bin`). Bootstrap tải,
   kiểm tra SHA-256, ghi vào phân vùng ứng dụng còn lại và khởi động lại.
6. Kiểm tra Serial có `RUNTIME_STARTED`, sau đó chạy `STATUS` để xem
   phiên bản, Wi-Fi, MQTT và số node. Dùng `CONFIG_REFRESH` để tải lại
   cấu hình SmartFarm khi cần. Runtime dùng lại Wi-Fi và URL đã lưu trong
   NVS. Khi cấu hình mới bị từ chối, Runtime giữ cấu hình đang dùng.

Gateway từng dùng IP mặc định cần được cấp URL trước khi nâng cấp hoặc cấp
lại qua USB sau đó. Khi đổi sang **môi trường SmartFarm khác**, dùng
`CONFIG_CLEAR` trên Runtime để xóa cấu hình gateway cũ trước khi nạp cấu hình
mới. Nếu còn token chưa dùng, hãy dùng `ENROLL|...` với dữ liệu môi trường mới.

### Lệnh Serial

| Firmware | Lệnh | Hành vi |
|---|---|---|
| Cả hai | `HELP`, `STATUS`, `BACKEND?` | Xem lệnh, trạng thái và địa chỉ backend. |
| Cả hai | `WIFI\|<ssid>\|<password>` | Lưu Wi-Fi. Khởi động lại để áp dụng. |
| Cả hai | `BACKEND\|<base-url>` | Cấp URL backend. Với Runtime, khởi động lại sau khi lưu. |
| Cả hai | `ENROLL\|<base-url>\|<id>\|<token>` | Lưu URL và dữ liệu enrollment. Runtime thử handshake lúc khởi động. |
| Bootstrap | `START_ENROLL`, `ENROLL_VERIFY` | Thử enrollment theo MAC hoặc handshake bằng token. |
| Bootstrap | `RESET_WIFI`, `RESET_ENROLLMENT` | Xóa Wi-Fi hoặc xóa cả Wi-Fi, URL và dữ liệu enrollment, rồi khởi động lại. |
| Runtime | `CONFIG_REFRESH` | Tải và áp dụng cấu hình từ backend. |
| Runtime | `CONFIG=<json-một-dòng>` | Nạp cấu hình do SmartFarm xuất qua Serial. |
| Runtime | `CONFIG_CLEAR` | Xóa cấu hình runtime đã lưu và ngắt MQTT. |

## Release

```powershell
git add .
git commit -m "Prepare SmartFarm firmware release"
git push origin main
git tag v1.1.1
git push origin v1.1.1
```

GitHub Actions sẽ tạo:

- `smartfarm-gateway-bootstrap-v1.1.1.bin`
- `smartfarm-gateway-ota-v1.1.1.bin`
- `smartfarm-node-nano-v1.1.1.hex`
- `SHA256SUMS.txt`

Sau khi Release được tạo, GitHub Webhook sẽ import release vào SmartFarm ở trạng thái `PendingReview`. Admin kiểm tra checksum rồi mới Approved.
