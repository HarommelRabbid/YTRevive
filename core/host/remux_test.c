/* Builds a progressive MP4 from two local DASH streams and reads it back like the Vita does.
 *
 * Make YouTube-like streams (init + sidx + moof/mdat fragments) and serve them with
 * rangesrv.py (Range requests, and a 302 first like googlevideo):
 *   ffmpeg -f lavfi -i testsrc2=size=640x360:rate=30 -t 125 -c:v libx264 -profile:v main -bf 2 -g 60 \
 *          -movflags +frag_keyframe+empty_moov+default_base_moof+global_sidx -frag_duration 5000000 v.mp4
 *   ffmpeg -f lavfi -i sine=sample_rate=44100 -t 125 -ac 2 -c:a aac \
 *          -movflags +frag_keyframe+empty_moov+default_base_moof+global_sidx -frag_duration 10000000 a.mp4
 *   python3 rangesrv.py DIR &        (port 8791)
 *   ./remux_test http://127.0.0.1:8791/v.mp4 VIDX http://127.0.0.1:8791/a.mp4 AIDX out.mp4
 * VIDX/AIDX = last byte of each file's sidx box. Then check out.mp4 with ffprobe / ffmpeg -f framemd5.
 * The host server does the same for /vp/ with YTC_TEST_MEDIA="vurl vidx aurl aidx". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../yt.h"
int main(int argc, char **argv) {
	if (argc < 6) { fprintf(stderr, "usage: remux_test video_url vidx_end audio_url aidx_end out.mp4\n"); return 2; }
	ytc_init();
	ytc_media *m = media_build_urls(argv[1], atoll(argv[2]), argv[3], atoll(argv[4]));
	if (!m) { puts("build failed"); return 1; }
	long long size = media_size(m);
	char *all = malloc(size);
	/* sequential, odd read sizes */
	long long pos = 0;
	int sizes[] = {65536, 1000, 333333, 7, 131072};
	for (int k = 0; pos < size; k++) {
		int n = ytc_media_read(m, pos, all + pos, sizes[k % 5]);
		if (n <= 0) { printf("read failed at %lld: %d\n", pos, n); return 1; }
		pos += n;
	}
	FILE *f = fopen(argv[5], "wb"); fwrite(all, 1, size, f); fclose(f);
	/* random access must give the same bytes */
	srand(1);
	char *tmp = malloc(200000);
	for (int i = 0; i < 300; i++) {
		long long off = ((long long)rand() * rand()) % size;
		int want = 1 + rand() % 200000, got = 0;
		while (got < want && off + got < size) {
			int n = ytc_media_read(m, off + got, tmp + got, want - got);
			if (n <= 0) break;
			got += n;
		}
		if (memcmp(tmp, all + off, got)) { printf("random read mismatch at %lld (+%d)\n", off, got); return 1; }
	}
	printf("ok: %lld bytes, sequential and 300 random reads agree\n", size);
	media_release(m);
	free(all); free(tmp);
	fflush(stdout);
	return 0;
}
