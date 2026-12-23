#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEV_PATH     "/dev/sbpipe0"
#define NUM_WRITERS  4
#define NUM_READERS  4
#define DEFAULT_SECS 60
#define PKT_MAGIC    0xA55A1234U

/*
 * Mỗi gói dữ liệu dài đúng 32 byte (<= 64 byte -> driver ghi nguyên tử).
 * 32 byte cũng là ước của 4096 (capacity mặc định), nên mỗi lần read(32)
 * sẽ nhận trọn vẹn đúng 1 gói nếu driver không bị race condition.
 */
struct stress_pkt {
	uint32_t magic;      /* Dấu nhận diện đầu gói (0xA55A1234) */
	uint32_t writer_id;  /* ID luồng ghi: 0..3 */
	uint64_t seq;        /* Số thứ tự gói tăng dần: 0, 1, 2, ... */
	uint64_t payload;    /* Dữ liệu sinh từ (writer_id, seq) */
	uint64_t checksum;   /* Mã kiểm tra toàn vẹn gói */
};

/* Bitmap đánh dấu các gói đã đọc của từng writer (1 bit / gói) */
struct seq_bitmap {
	pthread_mutex_t lock;
	uint8_t *bits;
	size_t num_bytes;
	uint64_t max_seq_seen;
	uint64_t recv_count;
	uint64_t dup_errors;
};

static volatile sig_atomic_t g_stop = 0;
static struct seq_bitmap g_bitmaps[NUM_WRITERS];

static uint64_t calc_payload(uint32_t wid, uint64_t seq)
{
	return ((uint64_t)wid << 48) ^ (seq * 0x9E3779B97F4A7C15ULL) ^ 0xCAFEBABE12345678ULL;
}

static uint64_t calc_checksum(const struct stress_pkt *p)
{
	return ((uint64_t)p->magic << 32) ^ p->writer_id ^ p->seq ^ p->payload ^ 0x55AA55AA55AA55AAULL;
}

static int bitmap_init(struct seq_bitmap *bm, size_t init_bytes)
{
	pthread_mutex_init(&bm->lock, NULL);
	bm->bits = calloc(1, init_bytes);
	if (!bm->bits)
		return -1;
	bm->num_bytes = init_bytes;
	bm->max_seq_seen = 0;
	bm->recv_count = 0;
	bm->dup_errors = 0;
	return 0;
}

static void bitmap_destroy(struct seq_bitmap *bm)
{
	free(bm->bits);
	pthread_mutex_destroy(&bm->lock);
}

/* Đánh dấu bit seq đã được đọc; trả về 0 nếu mới, 1 nếu bị đọc trùng, -1 nếu hết RAM */
static int bitmap_mark(struct seq_bitmap *bm, uint64_t seq)
{
	size_t byte_idx = (size_t)(seq >> 3);
	uint8_t mask = (uint8_t)(1U << (seq & 7U));
	int is_dup = 0;

	pthread_mutex_lock(&bm->lock);

	if (byte_idx >= bm->num_bytes) {
		size_t new_size = bm->num_bytes;
		uint8_t *new_bits;

		while (new_size <= byte_idx)
			new_size *= 2;
		new_bits = realloc(bm->bits, new_size);
		if (!new_bits) {
			pthread_mutex_unlock(&bm->lock);
			return -1;
		}
		memset(new_bits + bm->num_bytes, 0, new_size - bm->num_bytes);
		bm->bits = new_bits;
		bm->num_bytes = new_size;
	}

	if (bm->bits[byte_idx] & mask) {
		bm->dup_errors++;
		is_dup = 1;
	} else {
		bm->bits[byte_idx] |= mask;
		bm->recv_count++;
		if (seq + 1 > bm->max_seq_seen)
			bm->max_seq_seen = seq + 1;
	}

	pthread_mutex_unlock(&bm->lock);
	return is_dup;
}

struct writer_arg {
	int id;
	uint64_t written_pkts;
	uint64_t write_errors;
};

struct reader_arg {
	int id;
	uint64_t read_pkts;
	uint64_t corrupt_errors;
	uint64_t short_read_errors;
	uint64_t read_errors;
};

static void *writer_fn(void *arg)
{
	struct writer_arg *w = arg;
	struct stress_pkt pkt;
	int fd = open(DEV_PATH, O_WRONLY);
	uint64_t seq = 0;

	if (fd < 0) {
		w->write_errors++;
		return NULL;
	}

	while (!g_stop) {
		ssize_t n;

		pkt.magic = PKT_MAGIC;
		pkt.writer_id = (uint32_t)w->id;
		pkt.seq = seq;
		pkt.payload = calc_payload((uint32_t)w->id, seq);
		pkt.checksum = calc_checksum(&pkt);

		n = write(fd, &pkt, sizeof(pkt));
		if (n == (ssize_t)sizeof(pkt)) {
			seq++;
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			w->write_errors++;
			break;
		}
	}

	w->written_pkts = seq;
	close(fd);
	return NULL;
}

static void *reader_fn(void *arg)
{
	struct reader_arg *r = arg;
	struct stress_pkt pkt;
	int fd = open(DEV_PATH, O_RDONLY);

	if (fd < 0) {
		r->read_errors++;
		return NULL;
	}

	while (1) {
		ssize_t n = read(fd, &pkt, sizeof(pkt));

		if (n == 0)
			break; /* EOF: tất cả writer đã đóng */

		if (n < 0) {
			if (errno == EINTR)
				continue;
			r->read_errors++;
			break;
		}

		if (n != (ssize_t)sizeof(pkt)) {
			r->short_read_errors++;
			continue;
		}

		/* Kiểm tra toàn vẹn gói: magic, writer_id, payload, checksum */
		if (pkt.magic != PKT_MAGIC ||
		    pkt.writer_id >= NUM_WRITERS ||
		    pkt.payload != calc_payload(pkt.writer_id, pkt.seq) ||
		    pkt.checksum != calc_checksum(&pkt)) {
			r->corrupt_errors++;
			continue;
		}

		if (bitmap_mark(&g_bitmaps[pkt.writer_id], pkt.seq) < 0) {
			r->read_errors++;
			break;
		}
		r->read_pkts++;
	}

	close(fd);
	return NULL;
}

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

int main(int argc, char **argv)
{
	int duration = DEFAULT_SECS;
	int keeper_wfd;
	pthread_t wtids[NUM_WRITERS];
	pthread_t rtids[NUM_READERS];
	struct writer_arg wargs[NUM_WRITERS] = {0};
	struct reader_arg rargs[NUM_READERS] = {0};
	uint64_t total_written = 0, total_read = 0;
	uint64_t write_errors = 0, read_errors = 0;
	uint64_t corrupt_errors = 0, short_read_errors = 0;
	uint64_t dup_errors = 0, missing_errors = 0;
	int i, elapsed;

	setvbuf(stdout, NULL, _IONBF, 0);

	if (argc >= 2) {
		duration = atoi(argv[1]);
		if (duration <= 0)
			duration = DEFAULT_SECS;
	}

	if (sizeof(struct stress_pkt) != 32) {
		fprintf(stderr, "Unexpected stress_pkt size: %zu\n", sizeof(struct stress_pkt));
		return 1;
	}

	drain_device(DEV_PATH);

	/* Khởi tạo bitmap (mặc định 128 KB = theo dõi được ~1 triệu gói/writer, tự mở rộng) */
	for (i = 0; i < NUM_WRITERS; i++) {
		if (bitmap_init(&g_bitmaps[i], 128 * 1024) < 0) {
			fprintf(stderr, "Failed to allocate bitmap\n");
			return 1;
		}
	}

	/*
	 * Giữ sẵn 1 fd ghi trong luồng chính trước khi tạo các reader,
	 * để reader không bị gặp EOF sớm trước khi các luồng writer kịp open().
	 */
	keeper_wfd = open(DEV_PATH, O_WRONLY);
	if (keeper_wfd < 0) {
		perror("open keeper_wfd");
		return 1;
	}

	printf("=== TC14: Stress Test (%d writers + %d readers, %d seconds, pkt=%zuB) ===\n",
	       NUM_WRITERS, NUM_READERS, duration, sizeof(struct stress_pkt));
	fflush(stdout);

	for (i = 0; i < NUM_READERS; i++) {
		rargs[i].id = i;
		pthread_create(&rtids[i], NULL, reader_fn, &rargs[i]);
	}
	for (i = 0; i < NUM_WRITERS; i++) {
		wargs[i].id = i;
		pthread_create(&wtids[i], NULL, writer_fn, &wargs[i]);
	}

	/* Chạy đúng duration giây và in tiến độ mỗi 10 giây */
	for (elapsed = 0; elapsed < duration; elapsed++) {
		sleep(1);
		if ((elapsed + 1) % 10 == 0 || elapsed + 1 == duration) {
			printf("  ... elapsed %d/%d s\n", elapsed + 1, duration);
			fflush(stdout);
		}
	}

	/* Dừng các writer trước, chờ ghi xong, rồi đóng keeper_wfd để reader nhận EOF */
	g_stop = 1;
	for (i = 0; i < NUM_WRITERS; i++)
		pthread_join(wtids[i], NULL);

	close(keeper_wfd);

	for (i = 0; i < NUM_READERS; i++)
		pthread_join(rtids[i], NULL);

	/* Tổng hợp số liệu và kiểm tra từng bit của mỗi writer (tìm gói bị mất / thừa) */
	for (i = 0; i < NUM_WRITERS; i++) {
		uint64_t seq;

		total_written += wargs[i].written_pkts;
		write_errors += wargs[i].write_errors;
		dup_errors += g_bitmaps[i].dup_errors;

		for (seq = 0; seq < wargs[i].written_pkts; seq++) {
			size_t byte_idx = (size_t)(seq >> 3);
			uint8_t mask = (uint8_t)(1U << (seq & 7U));

			if (byte_idx >= g_bitmaps[i].num_bytes ||
			    !(g_bitmaps[i].bits[byte_idx] & mask)) {
				missing_errors++;
			}
		}
		if (g_bitmaps[i].max_seq_seen > wargs[i].written_pkts)
			corrupt_errors += (g_bitmaps[i].max_seq_seen - wargs[i].written_pkts);
	}

	for (i = 0; i < NUM_READERS; i++) {
		total_read += rargs[i].read_pkts;
		corrupt_errors += rargs[i].corrupt_errors;
		short_read_errors += rargs[i].short_read_errors;
		read_errors += rargs[i].read_errors;
	}

	for (i = 0; i < NUM_WRITERS; i++)
		bitmap_destroy(&g_bitmaps[i]);

	printf("  Written: %llu packets (%llu bytes)\n",
	       (unsigned long long)total_written,
	       (unsigned long long)(total_written * sizeof(struct stress_pkt)));
	printf("  Read   : %llu packets (%llu bytes)\n",
	       (unsigned long long)total_read,
	       (unsigned long long)(total_read * sizeof(struct stress_pkt)));
	printf("  Errors : corrupt=%llu, short_read=%llu, duplicate=%llu, missing=%llu, write_err=%llu, read_err=%llu\n",
	       (unsigned long long)corrupt_errors,
	       (unsigned long long)short_read_errors,
	       (unsigned long long)dup_errors,
	       (unsigned long long)missing_errors,
	       (unsigned long long)write_errors,
	       (unsigned long long)read_errors);

	if (total_written > 0 &&
	    total_written == total_read &&
	    corrupt_errors == 0 &&
	    short_read_errors == 0 &&
	    dup_errors == 0 &&
	    missing_errors == 0 &&
	    write_errors == 0 &&
	    read_errors == 0) {
		printf("[PASS] TC14: Stress test 4 writers + 4 readers (%d s) khong mat/trung/tron du lieu\n",
		       duration);
		return 0;
	}

	printf("[FAIL] TC14: Phat hien loi tinh dung dan du lieu trong stress test\n");
	return 1;
}
