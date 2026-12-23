#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define CAP_SYSFS "/sys/module/sbpipe/parameters/capacity"

static size_t g_capacity = 4096;
static int g_passed = 0;
static int g_failed = 0;

/* Trả về thời gian hiện tại (mili-giây) để đo thời gian luồng bị ngủ chờ */
static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* Đọc dung lượng capacity hiện tại của module từ /sys/module/sbpipe/parameters/capacity */
static size_t read_module_capacity(void)
{
	FILE *f = fopen(CAP_SYSFS, "r");
	unsigned int cap = 4096;

	if (f) {
		if (fscanf(f, "%u", &cap) != 1)
			cap = 4096;
		fclose(f);
	}
	return (size_t)cap;
}

/* Xả sạch dữ liệu còn sót trong thiết bị (không chặn) */
static void drain_device(const char *path)
{
	char tmp[256];
	int fd = open(path, O_RDONLY | O_NONBLOCK);

	if (fd < 0)
		return;
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
	close(fd);
}

static void report_result(const char *id, const char *name, int ok)
{
	if (ok) {
		printf("[PASS] %s: %s\n", id, name);
		g_passed++;
	} else {
		printf("[FAIL] %s: %s\n", id, name);
		g_failed++;
	}
}

/* TC01: Hai thiết bị độc lập /dev/sbpipe0 và /dev/sbpipe1 */
static int tc01_independent_devices(void)
{
	const char *m0 = "MSG_FOR_DEV0";
	const char *m1 = "OTHER_DATA_DEV1";
	char b0[64] = {0}, b1[64] = {0};
	int w0, w1, r0, r1;
	ssize_t n;
	int ok;

	drain_device(DEV0);
	drain_device(DEV1);

	w0 = open(DEV0, O_WRONLY);
	w1 = open(DEV1, O_WRONLY);
	r0 = open(DEV0, O_RDONLY);
	r1 = open(DEV1, O_RDONLY);

	n = write(w0, m0, strlen(m0));
	n = write(w1, m1, strlen(m1));
	n = read(r0, b0, sizeof(b0) - 1);
	n = read(r1, b1, sizeof(b1) - 1);
	(void)n;

	ok = (strcmp(b0, m0) == 0 && strcmp(b1, m1) == 0);

	close(w0);
	close(w1);
	close(r0);
	close(r1);
	return ok;
}

/* TC02: lseek() trả về -ESPIPE do stream_open() */
static int tc02_lseek_espipe(void)
{
	int fd = open(DEV0, O_RDONLY);
	off_t pos;
	int ok=0;

	if (fd < 0)
		return 0;
	errno = 0;
	pos = lseek(fd, 0, SEEK_SET);
	if (pos < 0 && errno == ESPIPE)
		ok = 1;
	close(fd);
	return ok;
}

/*
 * TC03: Kiểm tra read() đọc theo thứ tự FIFO, tối đa số byte yêu cầu và xóa khỏi buffer.
 * Các bước: ghi "ABCDEFGHIJ" (10 byte) -> đóng writer -> đọc 4 byte ("ABCD")
 *           -> đọc 10 byte (chỉ còn 6 byte "EFGHIJ") -> đọc tiếp phải trả 0 (EOF).
 */
static int tc03_read_fifo_and_consume(void)
{
	int wfd, rfd;
	char buf[16] = {0};
	ssize_t n1, n2, n3;

	drain_device(DEV0);
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0)
		return 0;

	/* Kiểm tra trường hợp biên: read(..., 0) khi rỗng & còn writer phải trả 0 ngay */
	if (read(rfd, buf, 0) != 0) {
		close(wfd);
		close(rfd);
		return 0;
	}

	/* Bước 1: Ghi 10 byte rồi đóng writer */
	if (write(wfd, "ABCDEFGHIJ", 10) != 10) {
		close(wfd);
		close(rfd);
		return 0;
	}
	close(wfd);

	/* Bước 2: Đọc 4 byte đầu -> phải nhận đúng "ABCD" */
	n1 = read(rfd, buf, 4);
	if (n1 != 4 || memcmp(buf, "ABCD", 4) != 0) {
		close(rfd);
		return 0;
	}

	/* Bước 3: Yêu cầu 10 byte nhưng chỉ còn 6 byte -> phải nhận đúng "EFGHIJ" */
	n2 = read(rfd, buf, 10);
	if (n2 != 6 || memcmp(buf, "EFGHIJ", 6) != 0) {
		close(rfd);
		return 0;
	}

	/* Bước 4: Đọc tiếp -> dữ liệu cũ đã bị xóa và hết writer nên phải trả 0 (EOF) */
	n3 = read(rfd, buf, 10);
	close(rfd);
	return (n3 == 0);
}

/* Tham số truyền cho luồng phụ chuyên gọi read() blocking và đo thời gian ngủ */
struct block_read_arg {
	int rfd;              /* fd để đọc */
	char buf[32];         /* buffer nhận dữ liệu */
	ssize_t ret;          /* giá trị trả về của read() */
	int err;              /* errno sau khi read() thoát */
	long long elapsed_ms; /* tổng thời gian read() bị chặn (ms) */
};

static void *reader_thread_fn(void *arg)
{
	struct block_read_arg *a = arg;
	long long t0 = now_ms();

	errno = 0;
	a->ret = read(a->rfd, a->buf, sizeof(a->buf));
	a->err = errno;
	a->elapsed_ms = now_ms() - t0;
	return NULL;
}

/*
 * TC04: Kiểm tra read() khi buffer rỗng & còn writer -> phải ngủ chờ đến khi có dữ liệu.
 * Các bước: mở wfd + rfd -> tạo luồng phụ gọi read() -> luồng chính ngủ 200ms rồi ghi "WAKEUP".
 * Đạt khi: luồng phụ nhận đúng "WAKEUP" và bị chặn >= 150ms (chứng tỏ thật sự đã ngủ).
 */
static int tc04_read_blocks_until_data(void)
{
	int wfd, rfd;
	pthread_t tid;
	struct block_read_arg arg = {0};
	int ok;

	drain_device(DEV0);
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0)
		return 0;

	/* Tạo luồng đọc trên buffer rỗng (còn wfd mở -> luồng này sẽ ngủ) */
	arg.rfd = rfd;
	pthread_create(&tid, NULL, reader_thread_fn, &arg);

	/* Chờ 200ms rồi ghi dữ liệu để đánh thức luồng đọc */
	usleep(200000);
	if (write(wfd, "WAKEUP", 6) != 6) {
		close(wfd);
		close(rfd);
		pthread_join(tid, NULL);
		return 0;
	}

	pthread_join(tid, NULL);
	close(wfd);
	close(rfd);

	ok = (arg.ret == 6 && memcmp(arg.buf, "WAKEUP", 6) == 0 && arg.elapsed_ms >= 150);
	return ok;
}

/*
 * TC05: Kiểm tra read() khi buffer rỗng & không còn writer -> trả về 0 (EOF).
 * Gồm 2 tình huống: (5a) không có writer từ đầu, (5b) đang ngủ chờ thì writer cuối đóng.
 */
static int tc05_read_eof_no_writers(void)
{
	int rfd, wfd;
	char buf[16];
	pthread_t tid;
	struct block_read_arg arg = {0};

	drain_device(DEV0);

	/* 5a: Không có writer nào mở -> read() phải trả 0 ngay lập tức */
	rfd = open(DEV0, O_RDONLY);
	if (rfd < 0)
		return 0;
	if (read(rfd, buf, sizeof(buf)) != 0) {
		close(rfd);
		return 0;
	}
	close(rfd);

	/* 5b: Luồng đọc đang ngủ chờ -> sau 150ms đóng writer cuối -> phải tỉnh dậy trả 0 */
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0)
		return 0;

	arg.rfd = rfd;
	pthread_create(&tid, NULL, reader_thread_fn, &arg);
	usleep(150000);
	close(wfd);

	pthread_join(tid, NULL);
	close(rfd);
	return (arg.ret == 0 && arg.elapsed_ms >= 100);
}

/*
 * TC06: Kiểm tra write() khi còn chỗ trống (> 64 byte) -> lưu nhiều byte nhất có thể.
 * Các bước: lấp sẵn gần đầy (chừa lại remain = 100 byte) -> gọi write(remain + 150 byte).
 * Đạt khi: write() trả về đúng remain (lưu hết chỗ trống còn lại, không ngủ).
 */
static int tc06_write_partial_fills_remaining(void)
{
	int wfd, rfd;
	size_t prefill = (g_capacity > 100) ? (g_capacity - 100) : (g_capacity / 2);
	size_t remain = g_capacity - prefill;
	char *buf = malloc(g_capacity + 256);
	ssize_t n1, n2;
	int ok = 0;

	if (!buf)
		return 0;
	memset(buf, 'X', g_capacity + 256);

	drain_device(DEV0);
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0)
		goto out;

	/* Lấp trước prefill byte -> còn trống đúng remain byte */
	n1 = write(wfd, buf, prefill);
	if (n1 != (ssize_t)prefill)
		goto out;

	/* Ghi > 64 byte và > remain -> phải lưu đúng remain byte rồi trả về ngay */
	n2 = write(wfd, buf, remain + 150);
	/* Trường hợp biên: write(..., 0) khi buffer đang đầy phải trả 0 ngay */
	ok = (n2 == (ssize_t)remain && write(wfd, buf, 0) == 0);

out:
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	drain_device(DEV0);
	free(buf);
	return ok;
}

/* Tham số truyền cho luồng phụ chuyên gọi write() blocking và đo thời gian ngủ */
struct block_write_arg {
	int wfd;              /* fd để ghi */
	char data[64];        /* dữ liệu cần ghi */
	size_t len;           /* số byte cần ghi */
	ssize_t ret;          /* giá trị trả về của write() */
	int err;              /* errno sau khi write() thoát */
	long long elapsed_ms; /* tổng thời gian write() bị chặn (ms) */
};

static void *writer_thread_fn(void *arg)
{
	struct block_write_arg *a = arg;
	long long t0 = now_ms();

	errno = 0;
	a->ret = write(a->wfd, a->data, a->len);
	a->err = errno;
	a->elapsed_ms = now_ms() - t0;
	return NULL;
}

/*
 * TC07: Kiểm tra write() khi buffer đầy -> phải ngủ chờ đến khi reader giải phóng chỗ.
 * Các bước: lấp đầy capacity byte -> tạo luồng phụ ghi thêm 32 byte -> luồng chính ngủ 200ms
 *           rồi đọc bớt 64 byte để đánh thức writer.
 * Đạt khi: writer ghi đủ 32 byte và bị chặn >= 150ms.
 */
static int tc07_write_blocks_when_full(void)
{
	int wfd, rfd;
	char *fill = malloc(g_capacity);
	char rbuf[64];
	pthread_t tid;
	struct block_write_arg arg = {0};
	int ok = 0;

	if (!fill)
		return 0;
	memset(fill, 'F', g_capacity);

	drain_device(DEV0);
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0)
		goto out;

	/* 7a: Lấp đầy hoàn toàn buffer -> ghi 32 byte phải ngủ chờ */
	if (write(wfd, fill, g_capacity) != (ssize_t)g_capacity)
		goto out;

	arg.wfd = wfd;
	memset(arg.data, 'Z', 32);
	arg.len = 32;
	pthread_create(&tid, NULL, writer_thread_fn, &arg);

	/* Chờ 200ms rồi đọc bớt 64 byte để giải phóng chỗ và đánh thức writer */
	usleep(200000);
	if (read(rfd, rbuf, 64) != 64) {
		pthread_join(tid, NULL);
		goto out;
	}

	pthread_join(tid, NULL);
	if (arg.ret != 32 || arg.elapsed_ms < 150)
		goto out;

	/*
	 * 7b: Buffer còn chỗ nhưng chưa đủ cho gói atomic <= 64B (còn trống 20B, ghi 40B)
	 *     -> writer phải ngủ chờ đủ 40B rồi mới ghi trọn 1 lần.
	 */
	drain_device(DEV0);
	if (write(wfd, fill, g_capacity - 20) != (ssize_t)(g_capacity - 20))
		goto out;

	memset(&arg, 0, sizeof(arg));
	arg.wfd = wfd;
	memset(arg.data, 'A', 40);
	arg.len = 40;
	pthread_create(&tid, NULL, writer_thread_fn, &arg);

	usleep(150000);
	if (read(rfd, rbuf, 30) != 30) {
		pthread_join(tid, NULL);
		goto out;
	}

	pthread_join(tid, NULL);
	ok = (arg.ret == 40 && arg.elapsed_ms >= 100);

out:
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	drain_device(DEV0);
	free(fill);
	return ok;
}

/*
 * TC08: Kiểm tra write() <= 64 byte lưu toàn bộ một lần, không xen kẽ giữa 4 writer.
 * Cách kiểm chứng: 4 luồng writer cùng ghi mỗi luồng 1000 gói 64 byte.
 * Mỗi gói gồm: [0x5A, writer_id, seq_low, seq_high, 60 byte giống nhau tính từ (id, seq)].
 * Luồng đọc đọc liên tiếp từng khối 64 byte: nếu có 2 writer xen kẽ nhau dù chỉ 1 byte,
 * cấu trúc gói 64 byte sẽ sai lệch ngay; đồng thời mảng seen[][] kiểm tra không mất/trùng gói.
 */
#define ATOMIC_WRITERS 4
#define ATOMIC_MSGS    1000
#define ATOMIC_LEN     64

struct atomic_writer_arg {
	int id; /* Mã số writer: 0..3 */
	int fd; /* fd ghi đã mở sẵn ở luồng chính (tránh race EOF sớm) */
	int ok; /* 1 nếu ghi trọn vẹn 1000 gói */
};

static void *atomic_writer_fn(void *arg)
{
	struct atomic_writer_arg *a = arg;
	int fd = a->fd;
	uint8_t msg[ATOMIC_LEN];
	int i;

	if (fd < 0) {
		a->ok = 0;
		return NULL;
	}

	a->ok = 1;
	for (i = 0; i < ATOMIC_MSGS; i++) {
		uint8_t fill = (uint8_t)((a->id * 53 + i) & 0xFF);

		msg[0] = 0x5A;                   /* Byte đánh dấu đầu gói */
		msg[1] = (uint8_t)a->id;         /* ID của writer */
		msg[2] = (uint8_t)(i & 0xFF);    /* Số thứ tự gói (byte thấp) */
		msg[3] = (uint8_t)((i >> 8) & 0xFF); /* Số thứ tự gói (byte cao) */
		memset(msg + 4, fill, ATOMIC_LEN - 4); /* 60 byte dữ liệu đặc trưng */

		if (write(fd, msg, ATOMIC_LEN) != ATOMIC_LEN) {
			a->ok = 0;
			break;
		}
	}

	close(fd);
	return NULL;
}

static int tc08_atomic_write_64b(void)
{
	pthread_t tids[ATOMIC_WRITERS];
	struct atomic_writer_arg args[ATOMIC_WRITERS];
	uint8_t seen[ATOMIC_WRITERS][ATOMIC_MSGS]; /* Đánh dấu gói (wid, seq) đã nhận */
	uint8_t frame[ATOMIC_LEN];
	int rfd, i, total = 0, ok = 1;

	memset(seen, 0, sizeof(seen));
	drain_device(DEV0);

	/* Mở sẵn reader và cả 4 writer fd TRƯỚC khi chạy thread để writers == 4 ngay từ đầu */
	rfd = open(DEV0, O_RDONLY);
	if (rfd < 0)
		return 0;

	for (i = 0; i < ATOMIC_WRITERS; i++) {
		args[i].id = i;
		args[i].fd = open(DEV0, O_WRONLY);
		args[i].ok = 0;
		if (args[i].fd < 0) {
			while (--i >= 0)
				close(args[i].fd);
			close(rfd);
			return 0;
		}
	}

	for (i = 0; i < ATOMIC_WRITERS; i++)
		pthread_create(&tids[i], NULL, atomic_writer_fn, &args[i]);

	/* Đọc lần lượt từng gói 64 byte cho đến khi hết dữ liệu (EOF) */
	while (1) {
		size_t got = 0;

		/* Gom đủ 64 byte cho 1 frame (phòng trường hợp read trả ít hơn 64 byte) */
		while (got < ATOMIC_LEN) {
			ssize_t n = read(rfd, frame + got, ATOMIC_LEN - got);

			if (n == 0)
				break; /* EOF: cả 4 writer đã đóng */
			if (n < 0) {
				if (errno == EINTR)
					continue;
				ok = 0;
				break;
			}
			got += (size_t)n;
		}

		if (got == 0)
			break; /* Kết thúc sạch tại ranh giới gói */
		if (got != ATOMIC_LEN) {
			ok = 0; /* Bị cụt/mất byte lẻ */
			break;
		}

		/* Kiểm tra tính nguyên vẹn của frame 64 byte (nếu lỗi vẫn đọc cạn tới EOF để writer không bị chặn) */
		if (ok) {
			int wid = frame[1];
			int seq = frame[2] | (frame[3] << 8);
			uint8_t expected_fill = (uint8_t)((wid * 53 + seq) & 0xFF);

			if (frame[0] != 0x5A || wid >= ATOMIC_WRITERS || seq >= ATOMIC_MSGS) {
				ok = 0;
			} else {
				for (i = 4; i < ATOMIC_LEN; i++) {
					if (frame[i] != expected_fill) {
						ok = 0; /* Dữ liệu bị trộn lẫn với writer khác */
						break;
					}
				}
				if (ok && seen[wid][seq])
					ok = 0; /* Bị đọc trùng gói */
				if (ok) {
					seen[wid][seq] = 1;
					total++;
				}
			}
		}
	}

	for (i = 0; i < ATOMIC_WRITERS; i++) {
		pthread_join(tids[i], NULL);
		if (!args[i].ok)
			ok = 0;
	}
	close(rfd);

	/* Phải nhận đủ đúng 4 * 1000 = 4000 gói không thiếu, không trùng, không trộn */
	return (ok && total == ATOMIC_WRITERS * ATOMIC_MSGS);
}

/*
 * TC09: Kiểm tra O_NONBLOCK trả về -EAGAIN trong mọi tình huống lẽ ra phải ngủ:
 *  - 9a: read() khi buffer rỗng và vẫn còn writer mở.
 *  - 9b: write() atomic (40 byte <= 64) khi chỉ còn 20 byte trống.
 *  - 9c: write() khi buffer đầy hoàn toàn.
 */
static int tc09_nonblock_eagain(void)
{
	int rfd, wfd;
	char *buf = malloc(g_capacity);
	char tmp[64];
	int ok = 0;

	if (!buf)
		return 0;
	memset(buf, 'N', g_capacity);

	drain_device(DEV0);
	wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	if (wfd < 0 || rfd < 0)
		goto out;

	/* 9a: read() trên buffer rỗng khi còn writer -> EAGAIN */
	errno = 0;
	if (read(rfd, tmp, 16) != -1 || errno != EAGAIN)
		goto out;

	/* 9b: ghi atomic 40 byte khi chỉ còn 20 byte trống -> EAGAIN */
	if (g_capacity >= 64) {
		if (write(wfd, buf, g_capacity - 20) != (ssize_t)(g_capacity - 20))
			goto out;
		errno = 0;
		if (write(wfd, tmp, 40) != -1 || errno != EAGAIN)
			goto out;
		/* Lấp nốt 20 byte cho đầy hẳn để test tiếp 9c */
		if (write(wfd, tmp, 20) != 20)
			goto out;
	} else {
		if (write(wfd, buf, g_capacity) != (ssize_t)g_capacity)
			goto out;
	}

	/* 9c: write() trên buffer đầy hẳn -> EAGAIN */
	errno = 0;
	if (write(wfd, tmp, 1) != -1 || errno != EAGAIN)
		goto out;

	ok = 1;
out:
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	drain_device(DEV0);
	free(buf);
	return ok;
}

/* Handler rỗng cho SIGUSR1 để đánh thức luồng đang ngủ mà không giết tiến trình */
static void sigusr1_handler(int sig)
{
	(void)sig;
}

/*
 * TC10: Kiểm tra read() và write() đang ngủ khi nhận signal -> trả -ERESTARTSYS.
 * Vì ta đăng ký sigaction KHÔNG có SA_RESTART, kernel sẽ đổi -ERESTARTSYS của driver
 * thành -1 với errno == EINTR ở user space.
 */
static int tc10_signal_interrupt(void)
{
	struct sigaction sa = {0};
	int wfd, rfd;
	pthread_t tid;
	struct block_read_arg rarg = {0};
	struct block_write_arg warg = {0};
	char *fill = malloc(g_capacity);
	int ok = 0;

	if (!fill)
		return 0;
	memset(fill, 'S', g_capacity);

	/* Đăng ký handler cho SIGUSR1 với sa_flags = 0 (không tự restart syscall) */
	sa.sa_handler = sigusr1_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, NULL);

	drain_device(DEV0);
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0)
		goto out;

	/* 10a: Cho luồng phụ ngủ trong read(), sau 150ms bắn SIGUSR1 -> phải trả EINTR */
	rarg.rfd = rfd;
	pthread_create(&tid, NULL, reader_thread_fn, &rarg);
	usleep(150000);
	pthread_kill(tid, SIGUSR1);
	pthread_join(tid, NULL);
	if (rarg.ret != -1 || rarg.err != EINTR)
		goto out;

	/* 10b: Lấp đầy buffer, cho luồng phụ ngủ trong write(), bắn SIGUSR1 -> phải trả EINTR */
	if (write(wfd, fill, g_capacity) != (ssize_t)g_capacity)
		goto out;

	warg.wfd = wfd;
	memset(warg.data, 'W', 16);
	warg.len = 16;
	pthread_create(&tid, NULL, writer_thread_fn, &warg);
	usleep(150000);
	pthread_kill(tid, SIGUSR1);
	pthread_join(tid, NULL);
	if (warg.ret != -1 || warg.err != EINTR)
		goto out;

	ok = 1;
out:
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	drain_device(DEV0);
	free(fill);
	return ok;
}

/*
 * TC11: Kiểm tra con trỏ user không hợp lệ -> trả -EFAULT và không làm thay đổi buffer.
 * Các bước: ghi "KEEP_ME_SAFE" -> gọi read() và write() với địa chỉ rác (void *)0x1
 *           (cả hai phải trả EFAULT) -> đọc lại bằng buffer hợp lệ phải còn nguyên "KEEP_ME_SAFE".
 */
static int tc11_invalid_user_pointer_efault(void)
{
	int wfd, rfd;
	const char *orig = "KEEP_ME_SAFE";
	char buf[32] = {0};
	int ok = 0;

	drain_device(DEV0);
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0)
		goto out;

	if (write(wfd, orig, strlen(orig)) != (ssize_t)strlen(orig))
		goto out;

	volatile uintptr_t bad_addr = 0x1;
	void *bad_ptr = (void *)bad_addr;

	/* read() vào địa chỉ không hợp lệ -> phải báo EFAULT và không xóa dữ liệu trong buffer */
	errno = 0;
	if (read(rfd, bad_ptr, strlen(orig)) != -1 || errno != EFAULT)
		goto out;

	/* write() từ địa chỉ không hợp lệ -> phải báo EFAULT và không ghi rác vào buffer */
	errno = 0;
	if (write(wfd, bad_ptr, 8) != -1 || errno != EFAULT)
		goto out;

	/* Đọc lại bằng con trỏ hợp lệ -> dữ liệu gốc phải còn nguyên vẹn */
	if (read(rfd, buf, sizeof(buf)) != (ssize_t)strlen(orig))
		goto out;
	if (strcmp(buf, orig) != 0)
		goto out;

	/*
	 * 11b: Kiểm tra -EFAULT ở đoạn thứ 2 khi bọc vòng (wrap-around):
	 * Cấp 2 trang nhớ liền nhau (trang 1 đọc/ghi được, trang 2 PROT_NONE).
	 * Con trỏ u_partial = page2 - 8 có 8 byte đầu hợp lệ, 8 byte sau lỗi.
	 * Lặp dịch head/tail qua toàn bộ vòng buffer theo bước 8 byte để chắc chắn
	 * đi qua đúng điểm bọc vòng (capacity - 8).
	 */
	{
		long pgsz = sysconf(_SC_PAGESIZE);
		char *mem = mmap(NULL, (size_t)pgsz * 2, PROT_READ | PROT_WRITE,
				 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (mem == MAP_FAILED)
			goto out;
		if (mprotect(mem + pgsz, (size_t)pgsz, PROT_NONE) != 0) {
			munmap(mem, (size_t)pgsz * 2);
			goto out;
		}

		char *u_partial = mem + pgsz - 8;
		const char *wrap_msg = "WRAP_OK_12345678"; /* 16 byte */
		char check[16];
		size_t steps = g_capacity / 8 + 2;
		size_t s;
		int wrap_ok = 1;

		memset(u_partial, 'Q', 8);

		for (s = 0; s < steps; s++) {
			if (write(wfd, wrap_msg, 16) != 16) {
				wrap_ok = 0;
				break;
			}
			errno = 0;
			if (read(rfd, u_partial, 16) != -1 || errno != EFAULT) {
				wrap_ok = 0;
				break;
			}
			errno = 0;
			if (write(wfd, u_partial, 16) != -1 || errno != EFAULT) {
				wrap_ok = 0;
				break;
			}
			if (read(rfd, check, 16) != 16 || memcmp(check, wrap_msg, 16) != 0) {
				wrap_ok = 0;
				break;
			}
			/* Dịch thêm 8 byte để phủ mọi vị trí chia hết cho 8 trên vòng buffer */
			if (write(wfd, "12345678", 8) != 8 || read(rfd, check, 8) != 8) {
				wrap_ok = 0;
				break;
			}
		}

		munmap(mem, (size_t)pgsz * 2);
		if (!wrap_ok)
			goto out;
	}

	ok = 1;
out:
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	drain_device(DEV0);
	return ok;
}

/* Tham số cho luồng phụ gọi poll() chờ sự kiện (POLLIN hoặc POLLOUT) tối đa 2000ms */
struct poll_wait_arg {
	int fd;
	short events;
	int ret;
	short revents;
	long long elapsed_ms;
};

static void *poll_thread_fn(void *arg)
{
	struct poll_wait_arg *a = arg;
	struct pollfd pfd = { .fd = a->fd, .events = a->events };
	long long t0 = now_ms();

	a->ret = poll(&pfd, 1, 2000);
	a->revents = pfd.revents;
	a->elapsed_ms = now_ms() - t0;
	return NULL;
}

/*
 * TC12: Kiểm tra poll() đầy đủ 6 tình huống:
 *  - 12a: Buffer rỗng (còn writer) -> chỉ POLLOUT, không POLLIN.
 *  - 12b: Có dữ liệu & còn chỗ trống -> cả POLLIN và POLLOUT.
 *  - 12c: Buffer đầy hẳn -> chỉ POLLIN, không POLLOUT.
 *  - 12d: poll() đang ngủ chờ POLLIN trên buffer rỗng -> được đánh thức khi writer ghi.
 *  - 12e: poll() đang ngủ chờ POLLOUT trên buffer đầy -> được đánh thức khi reader đọc.
 *  - 12f: Buffer rỗng và hết writer -> báo POLLHUP, không báo POLLIN.
 */
static int tc12_poll_behavior(void)
{
	int rwfd = -1, rfd = -1, wfd = -1;
	struct pollfd pfd;
	char *fill = malloc(g_capacity);
	char rbuf[64];
	pthread_t tid;
	struct poll_wait_arg parg = {0};
	int ok = 0;

	if (!fill)
		return 0;
	memset(fill, 'P', g_capacity);

	drain_device(DEV0);
	rwfd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (rwfd < 0)
		goto out;

	/* 12a: Rỗng (còn writer) -> không POLLIN, có POLLOUT */
	pfd.fd = rwfd;
	pfd.events = POLLIN | POLLOUT;
	if (poll(&pfd, 1, 0) != 1 || (pfd.revents & POLLIN) || !(pfd.revents & POLLOUT))
		goto out;

	/* 12b: Có dữ liệu và còn chỗ trống -> cả POLLIN và POLLOUT */
	if (write(rwfd, "HELLO", 5) != 5)
		goto out;
	if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLIN) || !(pfd.revents & POLLOUT))
		goto out;

	/* 12c: Buffer đầy hẳn -> có POLLIN, không POLLOUT */
	if (write(rwfd, fill, g_capacity - 5) != (ssize_t)(g_capacity - 5))
		goto out;
	if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLIN) || (pfd.revents & POLLOUT))
		goto out;

	close(rwfd);
	rwfd = -1;
	drain_device(DEV0);

	/* 12d: poll() đang ngủ chờ POLLIN được đánh thức khi writer ghi dữ liệu */
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0)
		goto out;

	parg.fd = rfd;
	parg.events = POLLIN;
	pthread_create(&tid, NULL, poll_thread_fn, &parg);
	usleep(150000);
	if (write(wfd, "GO", 2) != 2) {
		pthread_join(tid, NULL);
		goto out;
	}
	pthread_join(tid, NULL);
	if (parg.ret != 1 || !(parg.revents & POLLIN) ||
	    parg.elapsed_ms < 100 || parg.elapsed_ms >= 1500)
		goto out;

	/* 12e: poll() đang ngủ chờ POLLOUT khi buffer đầy được đánh thức khi reader đọc */
	drain_device(DEV0);
	if (write(wfd, fill, g_capacity) != (ssize_t)g_capacity)
		goto out;

	memset(&parg, 0, sizeof(parg));
	parg.fd = wfd;
	parg.events = POLLOUT;
	pthread_create(&tid, NULL, poll_thread_fn, &parg);
	usleep(150000);
	if (read(rfd, rbuf, 64) != 64) {
		pthread_join(tid, NULL);
		goto out;
	}
	pthread_join(tid, NULL);
	if (parg.ret != 1 || !(parg.revents & POLLOUT) ||
	    parg.elapsed_ms < 100 || parg.elapsed_ms >= 1500)
		goto out;

	/* 12f: Buffer rỗng và không còn writer -> báo POLLHUP, không báo POLLIN */
	close(wfd);
	wfd = -1;
	drain_device(DEV0);
	pfd.fd = rfd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 100) != 1 || (pfd.revents & POLLIN) || !(pfd.revents & POLLHUP))
		goto out;

	ok = 1;
out:
	if (rwfd >= 0) close(rwfd);
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	drain_device(DEV0);
	free(fill);
	return ok;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	g_capacity = read_module_capacity();
	printf("=== sbpipe Functional Tests (capacity=%zu) ===\n", g_capacity);

	report_result("TC01", "Hai thiet bi doc lap /dev/sbpipe0 va /dev/sbpipe1", tc01_independent_devices());
	report_result("TC02", "lseek() tra ve -ESPIPE (stream_open)", tc02_lseek_espipe());
	report_result("TC03", "read() FIFO, toi da so byte yeu cau va xoa khoi buffer", tc03_read_fifo_and_consume());
	report_result("TC04", "read() rong & con writer -> ngu cho co du lieu", tc04_read_blocks_until_data());
	report_result("TC05", "read() rong & het writer -> tra ve 0 (EOF)", tc05_read_eof_no_writers());
	report_result("TC06", "write() con cho trong -> luu nhieu byte nhat co the", tc06_write_partial_fills_remaining());
	report_result("TC07", "write() buffer day -> ngu cho reader giai phong cho", tc07_write_blocks_when_full());
	report_result("TC08", "write() <= 64 byte atomic, khong xen ke giua 4 writer", tc08_atomic_write_64b());
	report_result("TC09", "O_NONBLOCK tra ve -EAGAIN khi le ra phai ngu", tc09_nonblock_eagain());
	report_result("TC10", "read()/write() dang ngu nhan signal -> EINTR (-ERESTARTSYS)", tc10_signal_interrupt());
	report_result("TC11", "Con tro user khong hop le -> -EFAULT, buffer khong doi", tc11_invalid_user_pointer_efault());
	report_result("TC12", "poll() bao POLLIN khi co du lieu, POLLOUT khi con cho", tc12_poll_behavior());

	printf("=== Summary: %d passed, %d failed ===\n", g_passed, g_failed);
	if (g_failed > 0)
		return 1;
	return 0;
}
