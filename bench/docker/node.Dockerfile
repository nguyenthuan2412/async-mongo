# Node.js benchmark image (official mongodb driver). Build context: bench/node.
FROM node:22-slim
WORKDIR /b
COPY package.json package-lock.json ./
RUN npm ci --silent --omit=dev
COPY bench.mjs .
ENV NODE_ENV=production
ENTRYPOINT ["node", "bench.mjs"]
