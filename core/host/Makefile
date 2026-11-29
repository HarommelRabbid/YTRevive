CORE = ../buf.c ../yt.c ../gdata.c ../api.c ../cJSON.c
CFLAGS = -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-omit-frame-pointer

ytc_host: host.c $(CORE) ../*.h
	$(CC) $(CFLAGS) -o $@ host.c $(CORE) -lcurl -lpthread

clean:
	rm -f ytc_host
