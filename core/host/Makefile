CORE = ../auth.c ../buf.c ../yt.c ../gdata.c ../api.c ../media.c ../cJSON.c
CFLAGS = -DYTC_HOST_TEST -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-omit-frame-pointer

ytc_host: host.c $(CORE) ../*.h
	$(CC) $(CFLAGS) -o $@ host.c $(CORE) -lcurl -lpthread

clean:
	rm -f ytc_host
