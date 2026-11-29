FROM python:3.12-slim
RUN apt-get update && apt-get install -y --no-install-recommends ffmpeg curl unzip ca-certificates \
 && curl -fsSL https://deno.land/install.sh | DENO_INSTALL=/usr/local sh \
 && apt-get purge -y curl unzip && rm -rf /var/lib/apt/lists/*
WORKDIR /app
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt
COPY ytrevive ./ytrevive
COPY tools ./tools
ENV YTREVIVE_CACHE_DIR=/cache
VOLUME /cache
EXPOSE 8787
CMD ["python", "-m", "ytrevive"]
