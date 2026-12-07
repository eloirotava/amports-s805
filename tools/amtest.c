/*
 * amtest: alimenta um H.264 Annex-B em /dev/amstream_vbuf (o que a
 * libamcodec do LibreELEC faz) e mede os quadros entregues ao receptor de
 * bancada (/sys/module/amvdecw/parameters/quadros).
 *   amtest arquivo.h264 [largura altura fps]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define M 'S'
#define IOC_VFORMAT	_IOW(M, 0x04, int)
#define IOC_SYSINFO	_IOW(M, 0x0a, int)
#define IOC_PORT_INIT	_IO(M, 0x11)
#define IOC_SYNCENABLE	_IOW(M, 0x43, unsigned long)
#define VFORMAT_H264	2

struct dec_sysinfo {
	unsigned int format, width, height, rate, extra, status, ratio;
	void *param;
	unsigned long long ratio64;
};

static double agora(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static unsigned quadros(void)
{
	FILE *f = fopen("/sys/module/amvdecw/parameters/quadros", "r");
	unsigned q = 0;

	if (f) {
		if (fscanf(f, "%u", &q) != 1)
			q = 0;
		fclose(f);
	}
	return q;
}

int main(int argc, char **argv)
{
	struct dec_sysinfo si = { 0 };
	static char buf[64 * 1024];
	double t0, tfim = 0;
	unsigned q, qant = 0;
	size_t total = 0;
	int fd, in, n;

	if (argc < 2) {
		fprintf(stderr, "uso: %s arquivo.h264 [larg alt fps]\n", argv[0]);
		return 2;
	}
	in = open(argv[1], O_RDONLY);
	fd = open("/dev/amstream_vbuf", O_RDWR);
	if (in < 0 || fd < 0) {
		perror("open");
		return 1;
	}
	si.format = 2;	/* VIDEO_DEC_FORMAT_H264 (ordem em amstream.h) */
	si.width = argc > 3 ? atoi(argv[2]) : 1920;
	si.height = argc > 3 ? atoi(argv[3]) : 1080;
	si.rate = 96000 / (argc > 4 ? atoi(argv[4]) : 30);
	/* bit 1 = sync_outside: sem PTS no ES puro, nao espera o primeiro PTS */
	si.param = (void *)(unsigned long)(argc > 5 ? strtoul(argv[5], 0, 0) : 0x02);
	if (ioctl(fd, IOC_VFORMAT, VFORMAT_H264) || ioctl(fd, IOC_SYSINFO, &si)) {
		perror("ioctl formato");
		return 1;
	}
	if (ioctl(fd, IOC_SYNCENABLE, 0UL))
		perror("syncenable (segue)");
	if (ioctl(fd, IOC_PORT_INIT, 0)) {
		perror("port_init");
		return 1;
	}
	t0 = agora();
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		char *p = buf;

		while (n > 0) {
			int w = write(fd, p, n);

			if (w < 0) {
				if (errno == EAGAIN || errno == EINTR) {
					usleep(2000);
					continue;
				}
				perror("write");
				return 1;
			}
			p += w;
			n -= w;
			total += w;
		}
	}
	/* espera os quadros pararem de chegar (2 s sem novidade) */
	for (;;) {
		q = quadros();
		if (q != qant) {
			qant = q;
			tfim = agora();
		} else if ((tfim > 0 && agora() - tfim > 2.0) || agora() - t0 > 120) {
			break;
		}
		usleep(20000);
	}
	printf("%zu bytes, %u quadros em %.2f s = %.1f fps\n", total, qant,
	       tfim - t0, tfim > t0 ? qant / (tfim - t0) : 0.0);
	close(fd);
	return 0;
}
