# sbpipe

Trần Minh Chiến · 23020789 · Lập trình điều khiển thiết bị

Driver phát triển từ bài 5.3 của Lab 5. Hai thiết bị `/dev/sbpipe0` và `/dev/sbpipe1` có FIFO, mutex và hàng đợi riêng. Dung lượng mặc định là 4096 byte. Mỗi lần ghi từ 1 đến 64 byte cần đủ chỗ cho toàn bộ dữ liệu.

## Nền tảng

Script kiểm thử yêu cầu máy ảo Ubuntu x86-64, Linux 7.0.x và ít nhất 2 vCPU. Lần thực nghiệm ngày 21/12/2026 dùng VMware Workstation, Ubuntu 26.04.1 LTS, kernel `7.0.0-48-generic`, 4 vCPU và 6 GiB RAM.

## Biên dịch

Từ thư mục gốc của repository, chạy `cd sbpipe`. Thực hiện các lệnh dưới đây trong thư mục chứa `sbpipe.c` và `Makefile`.

```bash
uname -r
uname -m
nproc
lsb_release -a
sudo apt update
sudo apt install -y build-essential "linux-headers-$(uname -r)" kmod util-linux coreutils pahole
make W=1 CC=x86_64-linux-gnu-gcc
ls -l sbpipe.ko tests/negative/sbpipe_bad.ko tests/test_sbpipe tests/stress
```

Lệnh `make` tạo module chính, module đối chứng và hai chương trình C dùng pthread. Dùng `make clean` để dọn sản phẩm biên dịch.

## Thử thủ công trên hai thiết bị

Khi cả hai module đều chưa nạp, nạp `sbpipe.ko` với dung lượng mặc định và kiểm tra hai thiết bị.

```bash
sudo insmod ./sbpipe.ko
lsmod | grep sbpipe
ls -l /dev/sbpipe*
cat /sys/module/sbpipe/parameters/capacity
sudo dmesg | tail -10
```

Hai thiết bị phải có cùng major, minor lần lượt là 0 và 1, dung lượng mỗi thiết bị là 4096 byte. Trong lần chạy trên VMware, kernel cấp major 239. Số này có thể thay đổi giữa các lần nạp.

```bash
echo "Hello" | sudo tee /dev/sbpipe0
echo "Tran Minh Chien" | sudo tee /dev/sbpipe0
echo "23020789" | sudo tee /dev/sbpipe1
sudo cat /dev/sbpipe0
sudo cat /dev/sbpipe1
sudo cat /dev/sbpipe0 | wc -c
sudo cat /dev/sbpipe1 | wc -c
sudo rmmod sbpipe
```

Lệnh `cat` trên thiết bị 0 in `Hello` rồi `Tran Minh Chien` theo thứ tự ghi. Thiết bị 1 chỉ trả về `23020789`. Cả hai lần đếm bằng `wc -c` đều trả về 0 vì FIFO đã rỗng và không còn tiến trình mở thiết bị để ghi.

## Chạy toàn bộ kiểm thử

Có thể chạy trực tiếp sau khi biên dịch. Nếu đã thử thủ công, hãy gỡ module như ở lệnh cuối phần trên. Script yêu cầu cả hai module đều chưa nạp, sau đó tự nạp và gỡ từng module theo cấu hình của mỗi ca.

```bash
sudo bash ./run_tests.sh
echo $?
```

Khi tất cả 18 ca đạt, script in `ALL PASS` và trả mã 0. Mã khác 0 báo có lỗi. Riêng trong T17, T05 phải thất bại trên bản cố ý giữ mutex khi ngủ, báo `ETIMEDOUT` và thoát 42. T05 trên bản chuẩn vẫn phải đạt.

Mỗi lần chạy tạo một thư mục riêng trong `logs/` và in đường dẫn ở dòng `Saved logs`. Giữ nguyên toàn bộ `tests.log` và `dmesg.log` của lần chạy cuối cho phụ lục báo cáo.

## Kết quả trên VMware ngày 21/12/2026

Bộ kiểm thử đạt **18/18 ca** và in `ALL PASS`. T14 dùng 4 luồng ghi và 4 luồng đọc trên FIFO 257 byte. Vì 257 không chia hết cho 64, các bản ghi 64 byte phải đi qua biên của bộ đệm vòng.

| Chỉ số T14 | Kết quả |
|---|---:|
| Thời gian chạy | 60,001 giây |
| Bản ghi đã gửi | 2.258.556 |
| Bản ghi đã nhận | 2.258.556 |
| Tổng dữ liệu | 144.547.584 byte |
| Bản ghi mất / trùng / sai nội dung | 0 / 0 / 0 |

Các lỗi dự kiến trong log tương ứng với ba phép thử sau.

- **T15** kiểm tra `rmmod` bị từ chối khi còn file mở. Sau khi đóng file, script gỡ module thành công.
- **T16** kiểm tra driver từ chối `capacity=63` vì FIFO phải chứa được một lần ghi nguyên tử 64 byte. Các ca kiểm tra với dung lượng 64 và 97 byte đều đạt.
- **T17** chạy lại T05 trên `sbpipe_bad.ko`. Reader giữ mutex khi ngủ khiến writer không thể ghi để đánh thức reader. T05 hết thời gian chờ với `errno=110` và thoát 42. Trên module chính, T05 đã đạt.

T18 ghi nhận đủ hai mốc `BEGIN` và `END`, không phát hiện oops, BUG hay WARNING trong khoảng kiểm thử.

### Nhật ký đã lưu

- [Kết quả toàn bộ ca kiểm thử](../VMlogs/logs/20261221-122048-Wy27tW/tests.log)
- [Nhật ký kernel đầy đủ](../VMlogs/logs/20261221-122048-Wy27tW/dmesg.log)
- [Nhật ký kernel trong thời gian kiểm thử](../VMlogs/logs/20261221-122048-Wy27tW/dmesg-test.log)
- [Kết quả T05 trên module cố ý gây lỗi](../VMlogs/logs/20261221-122048-Wy27tW/negative.log)

## Các ca kiểm thử

Mỗi ca chức năng bắt đầu với FIFO rỗng, trừ khi có điều kiện khác ghi trong bảng. C là dung lượng FIFO. Mỗi ca T02–T13 có giới hạn 20 giây.

| Mã | Điều kiện và thao tác | Tiêu chí đạt |
|---|---|---|
| T01 | Nạp mặc định, đối chiếu hai node với sysfs và `/proc/devices`. | C = 4096, cùng major động, minor 0 và 1. |
| T02 | Mở đọc ghi, thử seek và I/O 0 byte. | Seek báo `ESPIPE`, I/O 0 byte giữ nguyên dữ liệu. |
| T03 | Ghi quá C, đọc C−13 byte, ghi tiếp rồi đọc hết. | Nhận đúng C byte theo thứ tự FIFO, đọc thêm báo `EAGAIN`. |
| T04 | Đọc khi chưa có writer, mở writer, ghi ba byte rồi đóng. | Lần lượt nhận EOF, `EAGAIN` khi rỗng có writer, đủ ba byte và EOF. |
| T05 | Cho reader chờ khi còn writer, sau đó ghi `wake`. | Reader thức và nhận đúng bốn byte. |
| T06 | Cho reader chờ, lần lượt đóng hai file ghi và bản sao qua `dup`. | Chỉ nhận EOF sau lần đóng cuối. |
| T07 | Ghi 65 byte khi đầy, sau đó đọc ra 5 byte. | Ghi không chặn báo `EAGAIN`, ghi chặn hoàn thành 5 byte khi có chỗ. |
| T08 | Thử ghi 1–64 byte khi thiếu một ô và khi vừa đủ. Thử ghi 65 byte khi trống 63 ô. | Khối nhỏ không bị ghi dở. Lần ghi 65 trả 63. |
| T09 | Gửi `SIGUSR1` khi đọc rỗng và ghi đầy đang chờ. | Cả hai lời gọi báo `EINTR`, dữ liệu còn nguyên. |
| T10 | Dùng trang `PROT_NONE` để gây lỗi sao chép ở đầu hoặc giữa thao tác qua biên. | Nhận `EFAULT`, không thêm hay mất dữ liệu. |
| T11 | Kiểm tra `poll` khi rỗng, đầy, còn một phần dữ liệu và khi chờ sự kiện. | Mặt nạ đúng ở cả ba trạng thái, đánh thức được cả hai hướng. |
| T12 | Khi minor 0 chờ đọc, ghi đầy minor 1 rồi ghi riêng vào minor 0. | Dữ liệu và EOF độc lập trên từng minor. |
| T13 | Dùng `fork` tạo hai tiến trình ghi và hai tiến trình đọc. | Đủ 4096 bản ghi 32 byte, mỗi mã xuất hiện đúng một lần. |
| T14 | C = 257, bốn luồng ghi và bốn luồng đọc, khối 64 byte, ít nhất 60 giây. | Các luồng đều có dữ liệu, tổng gửi bằng tổng nhận, không mất, lặp hoặc trộn. |
| T15 | Thử gỡ module khi file mở rồi đóng file và thử lại. | Lần đầu bị từ chối, lần sau gỡ sạch node, class và major. |
| T16 | Thử nạp C = 63, 64 và 97. | Từ chối 63, hai cấu hình còn lại qua T10, T03, T08 và T11. |
| T17 | Nạp `sbpipe_bad.ko` và chạy lại T05. | Phát hiện đúng lỗi giữ mutex khi ngủ sau 2 giây, mã thoát 42. |
| T18 | Theo dõi dmesg trước khi nạp đến sau khi gỡ. | Có đủ mốc, không lỗi thu log, không có oops, BUG hoặc WARNING. |

Giấy phép mã nguồn C và module là GPL-2.0.
