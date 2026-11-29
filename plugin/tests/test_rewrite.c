/* host unit test: gcc -I../src -o t test_rewrite.c && ./t */
#include <stdio.h>
#include <string.h>
static char g_server[160] = "http://192.168.1.50:8787";
#define log_printf(...) ((void)0)
#include "rewrite.h"

static int fails;
static void check(const char *in, const char *want) {
	const char *got = rewrite_url(in);
	if (strcmp(got, want)) { printf("FAIL\n  in:   %s\n  got:  %s\n  want: %s\n", in, got, want); fails++; }
	else printf("ok   %s\n  ->  %s\n", in, got);
}

int main(void) {
	check("http://gdata.youtube.com/feeds/api/standardfeeds/JP/most_popular?v=2&time=today&start-index=1&max-results=20",
	      "http://192.168.1.50:8787/feeds/api/standardfeeds/JP/most_popular?v=2&time=today&start-index=1&max-results=20");
	check("https://www.google.com/youtube/accounts/registerDevice",
	      "http://192.168.1.50:8787/youtube/accounts/registerDevice");
	check("https://accounts.google.com/o/oauth2/token", "http://192.168.1.50:8787/o/oauth2/token");
	check("http://gdata.youtube.com/feeds/api/users/Rick Astley/uploads?v=2",
	      "http://192.168.1.50:8787/feeds/api/users/Rick%20Astley/uploads?v=2");
	check("http://gdata.youtube.com/feeds/api/videos?v=2&q=caf\xc3\xa9+music",
	      "http://192.168.1.50:8787/feeds/api/videos?v=2&q=caf%C3%A9+music");
	check("HTTP://GDATA.YOUTUBE.COM:80/feeds/api/videos/abc", "HTTP://GDATA.YOUTUBE.COM:80/feeds/api/videos/abc"); /* scheme is case-sensitive in the app, left alone */
	check("http://gdata.youtube.com:80/feeds/api/videos/abc", "http://192.168.1.50:8787/feeds/api/videos/abc");
	check("http://i.ytimg.com/vi/dQw4w9WgXcQ/default.jpg", "http://i.ytimg.com/vi/dQw4w9WgXcQ/default.jpg");
	check("http://192.168.1.50:8787/vp/dQw4w9WgXcQ/22?itag=22&type=video%2Fmp4%3B",
	      "http://192.168.1.50:8787/vp/dQw4w9WgXcQ/22?itag=22&type=video%2Fmp4%3B");
	check("http://gdata.youtube.com", "http://192.168.1.50:8787/");
	check("http://gdata.youtube.com.evil.com/x", "http://gdata.youtube.com.evil.com/x");
	printf(fails ? "\n%d FAILED\n" : "\nall passed\n", fails);
	return fails != 0;
}
