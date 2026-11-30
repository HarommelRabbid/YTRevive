#include <stdio.h>
#include "../ytc.h"
void *ytc_malloc(size_t n);
int main(void) {
	static const struct { const char *m, *u; int want; } T[] = {
		{"POST", "http://www.google.com/youtube/accounts/registerDevice?developer=x", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/standardfeeds/JP/top_rated?v=2", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/videos?q=x&v=2", 1},
		{"POST", "http://gdata.youtube.com/feeds/api/videos/batch?v=2", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/videos/WbcJkNL7GyU?v=2", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/videos/WbcJkNL7GyU/related?v=2", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/videos/WbcJkNL7GyU/comments?v=2", 1},
		{"POST", "http://gdata.youtube.com/feeds/api/videos/WbcJkNL7GyU/comments", 1},
		{"POST", "http://gdata.youtube.com/feeds/api/videos/WbcJkNL7GyU/ratings", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/users/default/subscriptions?v=2", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/users/default/favorites?v=2", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/users/default", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/users/nxstalga?v=2", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/users/nxstalga/uploads?v=2", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/users/nxstalga/favorites?v=2", 0},
		{"GET", "http://gdata.youtube.com/feeds/api/playlists/PLabc?v=2", 1},
		{"POST", "http://gdata.youtube.com/feeds/api/playlists/PLabc", 1},
		{"GET", "http://gdata.youtube.com/schemas/2007/categories.cat", 1},
		{"GET", "http://gdata.youtube.com/vp/WbcJkNL7GyU/22", 1}, /* old video URLs still answered */
		{"GET", "http://192.168.1.2:8787/o/oauth2/auth", 0},
		{"POST", "https://accounts.google.com/o/oauth2/token", 1},
		{"GET", "http://ytrevive.local/yt3/ytc/AIdro_abc=s176-c-k-c0x00ffffff-no-rj", 1},
		{"POST", "http://gdata.youtube.com/feeds/api/videos/WbcJkNL7GyU/complaints", 1},
		{"POST", "http://gdata.youtube.com/feeds/api/users/default/favorites/batch", 1},
		{"POST", "http://gdata.youtube.com/feeds/api/users/default/subscriptions/batch?v=2.1", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/channels?q=cars&start-index=1&max-results=50&v=2.1", 1},
		{"GET", "http://gdata.youtube.com/feeds/api/channelstandardfeeds/most_viewed?start-index=1&max-results=20&time=all_time&v=2.1", 1},
		{"GET", "http://ytrevive.local/signin/start", 1},
	};
	int bad = 0;
	for (unsigned i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
		int w = ytc_wants(T[i].m, T[i].u);
		if (w != T[i].want) { printf("FAIL %s %s -> %d\n", T[i].m, T[i].u, w); bad++; }
	}
	printf("%s\n", bad ? "wants: FAILED" : "wants: all ok");
	return bad;
}
