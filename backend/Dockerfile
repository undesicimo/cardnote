FROM python:3.12-slim

WORKDIR /app
ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    CARDNOTE_DATA_DIR=/app/data

COPY requirements.txt .
RUN apt-get update \
    && apt-get install -y --no-install-recommends ffmpeg \
    && rm -rf /var/lib/apt/lists/* \
    && pip install --no-cache-dir -r requirements.txt \
    && install -d -m 0700 -o 10001 -g 10001 /app/data
COPY cardnote ./cardnote

USER 10001:10001
EXPOSE 8765
CMD ["python", "-m", "uvicorn", "cardnote.server:create_app", "--factory", "--host", "0.0.0.0", "--port", "8765"]
