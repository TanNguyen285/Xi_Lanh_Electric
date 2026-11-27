# Xi_Lanh_Electric

Chương trình Arduino UNO điều khiển động cơ xi-lanh theo thời gian, có hai chế độ chạy, hiển thị LCD 16x2 và có watchdog để đưa cơ cấu về hướng lên khi chương trình bị reset trong lúc đang chạy.

> **Lưu ý:** README này mô tả hành vi trong mã nguồn. Chương trình không đọc công tắc hành trình hay cảm biến vị trí; các mốc dừng được ước lượng bằng thời gian. Hãy kiểm tra cơ cấu và mạch công suất trước khi vận hành thực tế.

## Phần cứng và chân kết nối

| Chức năng | Arduino UNO | Ghi chú |
|---|---:|---|
| Chiều động cơ (DIR) | D5 | `HIGH` là xuống, `LOW` là lên theo cấu hình mặc định |
| Tốc độ động cơ (PWM) | D11 | Điều khiển qua mạch driver động cơ |
| Nút MODE | D12 | `INPUT_PULLUP`, nút nối chân xuống GND |
| Nút RUN/STOP | D13 | `INPUT_PULLUP`, nút nối chân xuống GND |
| LCD I2C | SDA/SCL | Địa chỉ `0x27`, LCD 16 cột x 2 dòng (UNO: SDA=A4, SCL=A5) |

Không nối động cơ trực tiếp vào chân Arduino. Mạch driver, nguồn động cơ và Arduino cần được đấu nối đúng theo thông số phần cứng; nối chung GND nếu mạch driver yêu cầu.

## Hai chế độ hoạt động

### Mode 90 mm: khởi tạo, chạy lặp và đếm chu kỳ

Mỗi lần cấp nguồn hoặc reset, `stage90` trở về `Init` và bộ đếm `runs` bắt đầu từ 0.

```text
STOP --nhấn RUN--> tăng tốc hướng XUỐNG
                         |
                         v
             XUỐNG 3.5 giây ở tốc độ tối đa
                (khóa nút trong lúc Init)
                         |
                         v
                  DỪNG 200 ms
                         |
                         v
       LÊN 200 ms ở tốc độ tối đa (sau khi ramp)
                         |
                         v
                  DỪNG 200 ms
                         |
                         v
      XUỐNG 200 ms ở tốc độ tối đa (sau khi ramp)
                         |
                         v
              runs = runs + 1
                 /           \
          runs < 100         runs = 100
              |                  |
              +--> DỪNG 200 ms   +--> DỪNG, hiện STOP
                    rồi lặp lại        ở vị trí cuối dự kiến*
```

`*` Vị trí cuối không được xác nhận bằng cảm biến; phụ thuộc vào thời gian, tải và cơ cấu thực tế.

- Bước XUỐNG 3.5 giây chỉ chạy một lần sau khi bật nguồn/reset. Khi bước này đang chạy, nút MODE và RUN/STOP được đọc nhưng không xử lý.
- Sau bước khởi tạo, một chu kỳ được đếm sau khi hoàn tất cả hai bước LÊN và XUỐNG ngắn. Chương trình dừng tự động sau 100 chu kỳ, sau bước XUỐNG cuối cùng.
- Khi dừng bằng nút RUN/STOP giữa đợt chạy, chương trình dừng PWM ngay và giữ `stage90 = Work`. Nhấn RUN để chạy tiếp sẽ XUỐNG an toàn 0.5 giây, dừng 200 ms, rồi tiếp tục các bước LÊN/XUỐNG ngắn. Bước xuống 0.5 giây này không được tính vào `runs`.
- Sau khi đủ 100 chu kỳ, nhấn RUN bắt đầu đợt mới: bộ đếm về 0 và vẫn vào `Work`, không chạy lại bước khởi tạo 3.5 giây.
- `stage90` chỉ trở về `Init` khi khởi động lại/reset; bộ đếm `runs` là biến RAM nên cũng về 0 sau reset.

### Mode 30 mm: một lần chạy có giới hạn

```text
STOP --nhấn RUN--> tăng tốc hướng LÊN
                         |
                         v
       hết 1 giây tính từ lúc bắt đầu RUN
                         |
                         v
                   DỪNG, hiện STOP
```

Mode này chỉ chạy một lần, theo hướng `DIR_UP`, rồi tự dừng. Mốc 1 giây tính từ lúc bắt đầu RUN (trước khi ramp kết thúc), không phải 1 giây ở tốc độ tối đa. Nút RUN/STOP vẫn dùng được để dừng sớm.

## Nút nhấn và chuyển mode

Mặc định `MODE_BUTTON_TOGGLE` bằng `1`:

- Nhấn nút MODE khi đang STOP để đổi qua lại giữa Mode 30 mm và Mode 90 mm.
- Đổi mode không làm chạy động cơ.
- Trong Mode 90 mm, nút bị khóa trong giai đoạn Init; các giai đoạn khác có thể đổi mode khi đang STOP.
- Nhấn RUN khi STOP để bắt đầu. Nhấn RUN khi đang chạy để dừng ngay, ngoại trừ lúc nút bị khóa trong Init.
- Nút được chống dội bằng phần mềm 30 ms; tín hiệu nhấn là mức LOW.

Nếu đổi `MODE_BUTTON_TOGGLE` thành `0`, logic chọn mode thay đổi: giữ chân MODE ở LOW để chọn Mode 90 mm; thả nút để chọn Mode 30 mm. Khi dừng, mode được cập nhật theo mức chân.

## Tăng tốc và thời gian

PWM tăng từ 0 lên tối đa 255, mỗi 30 ms tăng 15 đơn vị (17 bước, khoảng 510 ms). Thời gian của các bước `DownLong`, `ResumeDown`, `UpShort` và `DownShort` bắt đầu tính khi PWM đã đạt mức tối đa. Vì vậy thời gian chuyển động thực tế gồm cả khoảng ramp và thời gian đặt bên dưới.

| Hằng số trong mã | Giá trị | Ý nghĩa |
|---|---:|---|
| `RAMP_STEP` / `RAMP_MS` | 15 / 30 ms | Bước và chu kỳ tăng PWM |
| `DOWN_LONG_MS` | 3500 ms | Bước khởi tạo xuống trong Mode 90 mm |
| `RESUME_DOWN_MS` | 500 ms | Bước xuống khi RUN lại sau STOP |
| `UP_SHORT_MS` / `DOWN_SHORT_MS` | 200 / 200 ms | Hai bước của mỗi chu kỳ làm việc |
| `PAUSE_MS` | 200 ms | Thời gian dừng giữa các bước |
| `SINGLE_MS` | 1000 ms | Giới hạn Mode 30 mm, tính từ lúc RUN bắt đầu |
| `MAX_RUNS` | 100 | Số chu kỳ Mode 90 mm trước khi tự dừng |

Đây là các mốc thời gian trong firmware, không phải số đo hành trình chính xác theo mm. Tải và tốc độ động cơ có thể làm vị trí thực tế khác nhau.

## LCD

LCD I2C 16x2 mặc định ở địa chỉ `0x27` hiển thị:

- Dòng 1: mode (`Mode:90mm` hoặc `Mode:30mm`) và trạng thái `RUN`/`STOP`.
- Dòng 2: bộ đếm `Runs`.
- Sau reset, dòng 2 hiển thị nguyên nhân reset (`RST:WDT`, `RST:BOR`, `RST:EXT`, `RST:POR` hoặc `RST:?`) trong khoảng 1.5 giây. Nếu phát hiện cơ cấu đang chạy trước reset, dòng 1 hiển thị `Reset-da keo len`.

LCD chỉ được cập nhật khi động cơ đã dừng ít nhất 1 giây hoặc trong một khoảng an toàn của thời gian dừng 200 ms. `LCD_REINIT_MS = 0` nên tự động khởi tạo lại LCD định kỳ đang tắt.

## Watchdog và xử lý reset

Trước khi bắt đầu chạy, chương trình ghi cờ hoạt động vào EEPROM; khi dừng bình thường, cờ này được xóa trước khi cắt motor.

Nếu watchdog phát hiện chương trình bị treo trong lúc cơ cấu đang chạy:

1. ISR watchdog cắt PWM, chờ 100 ms, chuyển DIR sang hướng LÊN và cấp PWM 200.
2. Nếu watchdog tiếp tục reset bộ điều khiển, lúc khởi động chương trình đọc thấy cờ EEPROM còn lưu.
3. Chương trình ramp hướng LÊN, duy trì tối đa trong phần còn lại của khoảng 3.7 giây, sau đó dừng motor và xóa cờ EEPROM.
4. LCD hiện thông báo đã kéo lên và nguyên nhân reset nếu nhận diện được.

Cờ EEPROM cũng giúp phát hiện mất nguồn/reset khi đang chạy; cơ cấu sẽ được kéo lên trong lần khởi động tiếp theo. Đây là cơ chế bảo vệ phần mềm theo thời gian, không thay thế nút dừng khẩn cấp, công tắc hành trình, che chắn cơ khí hay các biện pháp an toàn phù hợp.

## Build và nạp chương trình

Dự án dùng PlatformIO, Arduino framework, board Arduino Uno và thư viện `LiquidCrystal_I2C` (xem [platformio.ini](platformio.ini)).

```sh
pio run -e uno
pio run -e uno -t upload
```

Mã điều khiển chính nằm trong [src/main.cpp](src/main.cpp). Các giá trị chân, chiều quay và thời gian có thể điều chỉnh tại phần cấu hình đầu file.
