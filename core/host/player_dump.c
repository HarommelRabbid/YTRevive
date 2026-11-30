#include <stdio.h>
#include <string.h>
#include "../yt.h"
int host_main(int, char **);
int main(int argc, char **argv) {
	ytc_init();
	char body[200];
	snprintf(body, sizeof(body), "\"videoId\":\"%s\",\"contentCheckOk\":true,\"racyCheckOk\":true", argc > 1 ? argv[1] : "8RZSzIpNM8s");
	it_search("test", 0, 0); /* gets visitorData first */
	int st = 0;
	cJSON *r = it_call(CLIENT_VISIONOS, "player", body, 0, &st);
	printf("status %d playability %s\n", st, jstr(J(r, "playabilityStatus"), "status"));
	const cJSON *af = J(J(r, "streamingData"), "adaptiveFormats");
	for (const cJSON *f = af ? af->child : 0; f; f = f->next) {
		const cJSON *ir = J(f, "initRange"), *xr = J(f, "indexRange");
		printf("itag %3d %-40s %8s len=%-10s init=%s-%s index=%s-%s %s\n", (int)cJSON_GetNumberValue(J(f, "itag")), jstr(f, "mimeType"),
		       jstr(f, "qualityLabel") ? jstr(f, "qualityLabel") : "", jstr(f, "contentLength"), jstr(ir, "start"), jstr(ir, "end"),
		       jstr(xr, "start"), jstr(xr, "end"), jstr(f, "url") ? "url" : "NO URL");
	}
	cJSON_Delete(r);
	return 0;
}
