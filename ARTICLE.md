# Funcionamento detalhado do backend C para a Rinha de Backend 2026

Este texto explica o funcionamento do código atual a partir de dois pontos de vista: primeiro, o que o desafio pede; depois, como o programa em C transforma essas regras em uma implementação voltada a latência baixa. A explicação segue o fluxo completo: documentação do desafio, geração do `index.bin`, carregamento do índice, vetorização da requisição, busca vetorial, cálculo do score e resposta HTTP.

A ideia central do projeto é simples de dizer, mas difícil de executar dentro dos limites da Rinha: receber um payload JSON de transação, transformar esse payload no mesmo vetor de 14 dimensões usado pelo dataset de referência, encontrar rapidamente os vizinhos mais próximos entre 3 milhões de referências rotuladas e responder se a transação deve ser aprovada ou negada. A implementação escolhe fazer isso em C, com um índice IVF pré-processado, vetores quantizados em `int16`, busca aproximada controlada e uma camada HTTP minimalista com `io_uring` e Unix Domain Sockets. Na versão atual, o runtime também reorganiza os vetores do índice para um layout AoSoA16 por cluster, pensado especificamente para o scan AVX2 em blocos de 16 pontos.

---

## 1. O que o desafio exige

A documentação da Rinha define uma API muito pequena. A solução deve responder na porta 9999, mas essa porta pertence ao load balancer. Atrás dele precisam existir pelo menos duas instâncias de API. O load balancer não pode aplicar regra de negócio; ele só distribui as requisições. A topologia mínima é, portanto:

```text
cliente -> load balancer :9999 -> api1/api2
```

O backend precisa expor dois endpoints:

```text
GET  /ready
POST /fraud-score
```

O `GET /ready` é só a verificação de prontidão. O `POST /fraud-score` recebe uma transação em JSON e deve responder algo como:

```json
{
  "approved": false,
  "fraud_score": 1.0
}
```

O teste compara o campo `approved` com o esperado. A documentação diz que os payloads do teste foram rotulados usando k-NN com `k=5` e distância euclidiana sobre vetores de 14 dimensões. Para cada transação, a regra conceitual é:

```text
1. transformar o payload em vetor de 14 dimensões;
2. encontrar os 5 vetores de referência mais próximos;
3. contar quantos dos 5 são fraude;
4. fraud_score = fraudes / 5;
5. approved = fraud_score < 0.6.
```

Como `k=5`, os únicos scores possíveis são:

```text
0 fraudes -> fraud_score 0.0 -> approved true
1 fraude  -> fraud_score 0.2 -> approved true
2 fraudes -> fraud_score 0.4 -> approved true
3 fraudes -> fraud_score 0.6 -> approved false
4 fraudes -> fraud_score 0.8 -> approved false
5 fraudes -> fraud_score 1.0 -> approved false
```

O ponto crítico é a fronteira entre `2/5` e `3/5`. Um único vizinho trocado pode transformar uma transação legítima em falsa positiva ou uma fraude em falsa negativa. Por isso o código tenta manter uma busca rápida, mas com cuidado especial para preservar a qualidade que você mediu nos testes.

O desafio também impõe limites fortes de infraestrutura: a solução inteira deve caber em 1 CPU e 350 MB de memória, em rede `bridge`, sem modo `host` e sem `privileged`. A submissão oficial roda em um Mac Mini Late 2014 com Ubuntu 24.04, então diferenças de CPU, cache, Docker, kernel e escalonamento importam muito.

---

## 2. As 14 dimensões do vetor

A documentação define uma normalização fixa. Cada payload vira um vetor com esta ordem:

```text
0  amount
1  installments
2  amount_vs_avg
3  hour_of_day
4  day_of_week
5  minutes_since_last_tx
6  km_from_last_tx
7  km_from_home
8  tx_count_24h
9  is_online
10 card_present
11 unknown_merchant
12 mcc_risk
13 merchant_avg_amount
```

A função `limitar`, ou `clamp`, mantém quase tudo no intervalo `[0, 1]`. A exceção oficial é quando `last_transaction` vem como `null`. Nesse caso, as dimensões 5 e 6 recebem `-1`, porque não existe transação anterior para calcular tempo ou distância.

O código preserva isso. No arquivo `vectorizer.c`, a função central é:

```c
int vectorizer_build(char *body, size_t body_len, float q[DIM])
```

Ela lê o corpo JSON da requisição e escreve o vetor final em `q[14]`. Esse vetor ainda é `float` nessa etapa. A quantização para `int16` acontece depois, dentro da busca, para comparar a query contra o índice já quantizado.

---

## 3. Visão geral da arquitetura do código

O `src` atual está organizado assim:

```text
common.h             constantes, helpers, quantização e leitura de env
config.c/h           carrega configurações por variáveis de ambiente
build_index.c        gera o index.bin IVF6 a partir do references.json.gz
mcc_risk.c/h         carrega tabela de risco por MCC
http_responses.c/h   pré-monta respostas HTTP
vectorizer.c/h       transforma payload JSON em vetor de 14 dimensões
ivf_search.c/h       faz a busca vetorial no índice IVF, usando bbox pruning e scan AoSoA16
dataset.c/h          carrega index.bin em memória otimizada
main.c               inicialização do processo
io_uring_server.c/h  servidor HTTP minimalista com io_uring
```

A execução se divide em dois mundos:

```text
mundo offline:
  build_index references.json.gz index.bin

mundo runtime:
  main -> carrega config, mcc_risk, index.bin -> sobe servidor -> responde requests
```

O `build_index` é caro de propósito. Ele pode gastar muito tempo antes do container subir. A meta é economizar trabalho no runtime. O runtime, por outro lado, é construído para tocar o mínimo possível de memória, fazer poucas syscalls e evitar qualquer trabalho que não seja necessário por request.

---

# Parte I — geração do índice

## 4. Por que existe um `index.bin`

O dataset oficial contém milhões de vetores rotulados. Se a API fosse ler `references.json.gz` no startup, parsear JSON, normalizar, ordenar, montar estruturas e só então aceitar tráfego, ela gastaria tempo e memória demais. Pior: se fizesse uma busca exata ingênua por request, teria que comparar cada query contra 3 milhões de referências, o que não cabe em p99 sub-1ms.

O índice pré-processado resolve isso em duas camadas:

```text
1. o dataset é transformado em binário compacto;
2. os vetores são agrupados em clusters IVF para reduzir a busca por request.
```

IVF significa, na prática, “arquivo invertido por clusters”. O dataset é dividido em `K=2048` grupos. Cada grupo tem um centróide. Em runtime, a query primeiro escolhe os centróides mais próximos e só escaneia os pontos desses clusters, em vez de escanear as 3 milhões de referências.

Esse design não é k-NN exato global, mas foi ajustado para produzir 0 FP e 0 FN nos testes que você mediu, com `NPROBE=8` e retry pequeno.

---

## 5. Constantes fundamentais do índice

No `build_index.c`:

```c
#define DIM 14
#define IVF_K 2048
#define FIX_SCALE 10000.0f
```

`DIM=14` vem da documentação. `IVF_K=2048` define o número de clusters. `FIX_SCALE=10000` define a quantização: um valor normalizado como `0.1234` vira aproximadamente `1234` em `int16`.

Essa quantização é uma das decisões mais importantes do projeto. O dataset de referência e a query passam a ser comparados em inteiros. Isso reduz memória e deixa a distância muito mais rápida. Em vez de somar diferenças de `float`, o runtime soma quadrados de diferenças entre `int16`.

---

## 6. Leitura de `references.json.gz`

A geração começa em:

```c
parse_references_stream(argv[1])
```

O código aceita arquivo `.gz` ou arquivo plain. Para `.gz`, usa `zlib`:

```c
sf->gz = gzopen(path, "rb");
gzread(...)
```

A leitura é streaming. O arquivo é lido em chunks, o buffer vai sendo preservado quando um objeto JSON fica incompleto entre dois pedaços, e a função procura pelos campos:

```text
"vector"
"label"
```

Cada referência traz um vetor de 14 floats e um label. O label vira:

```c
uint8_t label = ... "fraud" ... ? 1 : 0;
```

O vetor é armazenado em:

```c
static float *vectors;
static uint8_t *labels;
```

Durante o build, manter os vetores em `float` é aceitável. O custo de memória acontece fora do runtime da API. Com 3 milhões de vetores e 14 dimensões, só os floats ocupam cerca de:

```text
3.000.000 * 14 * 4 bytes ≈ 168 MB
```

Esse custo não importa para o container final da API, desde que o `index.bin` gerado seja compacto.

---

## 7. Treinamento dos centróides: k-means pesado

Depois de ler as referências, `build_index` treina o IVF. O código atual usa uma versão pesada de k-means, definida por:

```c
train_kmeans_best(...)
```

Os defaults são agressivos:

```text
IVF_TRAIN_SAMPLE      = N inteiro
IVF_TRAIN_ITERS       = 60
IVF_FULL_REFINE_ITERS = 3
IVF_RESTARTS          = 4
IVF_SEED              = 42
IVF_KMEANSPP          = 1
```

A intenção é clara: gastar build para reduzir p99. Quanto melhores os centróides, maior a chance de os vizinhos corretos caírem nos primeiros clusters. Isso permite usar `IVF_NPROBE=8` em runtime em vez de 12, 16 ou mais.

### 7.1 Amostragem sem reposição

A função:

```c
make_sample(sample_n, seed)
```

faz uma seleção determinística sem reposição via Fisher-Yates parcial. Quando `sample_n=N`, na prática usa o dataset inteiro. A seed fixa permite reproduzir o índice.

### 7.2 Inicialização k-means++

Se `IVF_KMEANSPP=1`, a inicialização é feita por:

```c
init_centroids_kmeanspp(...)
```

O k-means++ escolhe centróides iniciais tentando espalhá-los pelo espaço. Ele mantém, para cada ponto do sample, a distância ao centróide mais próximo já escolhido. O próximo centróide é sorteado com probabilidade proporcional a essa distância. Em termos práticos, isso reduz a chance de começar com vários centróides no mesmo lugar e deixar regiões importantes mal representadas.

No log do build aparecem linhas como:

```text
kmeans++ init: centroid 128/2048 total=...
```

Esse `total` é a soma das distâncias mínimas atuais e vai caindo à medida que novos centróides são adicionados.

### 7.3 Lloyd pass

A etapa principal do k-means é o algoritmo de Lloyd, implementado em:

```c
lloyd_pass(...)
```

Cada passagem faz:

```text
1. zerar soma e contagem de cada cluster;
2. para cada vetor, achar o centróide mais próximo;
3. somar o vetor no cluster escolhido;
4. recalcular cada centróide como média dos pontos atribuídos;
5. medir inertia, isto é, soma das distâncias ao centróide.
```

Se um cluster fica vazio, ele é reinicializado com um ponto aleatório do conjunto usado na passagem. Isso evita que o índice final tenha centróides mortos.

### 7.4 Full refine

Depois das 60 iterações de treino, o código faz algumas iterações completas sobre todo o dataset:

```c
for (it = 0; it < full_refine_iters; it++)
    lloyd_pass(NULL, N, ...)
```

Quando `indices == NULL`, a função usa todos os vetores `0..N-1`. Isso refina os centróides com o dataset real inteiro, não só com um sample. No seu caso, como o sample default já é N inteiro, o full refine ainda serve como mais algumas passagens finais de estabilização.

### 7.5 Restarts e escolha do melhor índice

O k-means pode cair em mínimos locais. Por isso `train_kmeans_best` roda vários restarts com seeds diferentes. Para cada restart, calcula:

```c
compute_inertia(NULL, N, centroids, k, final_counts)
```

O melhor restart é o de menor inertia global. O build também imprime estatísticas de cluster:

```text
avg, p50, p90, p95, p99, max, empty
```

Isso é importante para p99. Mesmo se o cluster médio tiver cerca de 1465 pontos, clusters muito grandes podem aumentar a cauda. Um índice com `p99` e `max` menores tende a ser mais previsível.

---

## 8. Atribuição final dos pontos aos clusters

Depois de escolher os melhores centróides, o build faz a atribuição final:

```c
for cada vetor i:
    c = nearest_centroid_with_dist(i, centroids, k, &d)
    assign[i] = c
    counts[c]++
```

A partir de `counts`, monta `offsets`:

```c
offsets[0] = 0;
offsets[c + 1] = offsets[c] + counts[c];
```

No arquivo final, cada cluster ocupa um intervalo contínuo:

```text
cluster c -> posições [offsets[c], offsets[c+1])
```

Isso é crucial para o runtime. Quando a busca decide escanear um cluster, ela só precisa pegar `start` e `end` e percorrer um range contínuo de memória.

---

## 9. Ordenação interna dos pontos

Antes de gravar o índice, o build cria um array:

```c
typedef struct {
    uint32_t idx;
    uint32_t cluster;
    float dist;
} order_item_t;
```

Cada item representa um vetor original, o cluster atribuído e a distância dele ao centróide do cluster.

Depois ordena por:

```text
1. cluster;
2. distância ao centróide;
3. idx original.
```

Isso organiza o arquivo de forma que os pontos de cada cluster fiquem juntos. A ordenação por distância ao centróide também tende a colocar os pontos mais centrais primeiro. No runtime atual, o cluster é escaneado inteiro, então essa ordem não altera a resposta. Mas ela melhora previsibilidade e abre espaço para otimizações futuras.

---

## 10. Quantização e bounding boxes

Na etapa final do build, cada vetor float é convertido para `int16`:

```c
int16_t qv = quantize_i16(v[j]);
```

A função faz:

```text
1. clamp em [-1, 1];
2. multiplica por 10000;
3. arredonda para o inteiro mais próximo;
4. limita em [-10000, 10000].
```

O `-1` é preservado para os campos de `last_transaction: null`, virando `-10000` no formato inteiro. Valores normais em `[0,1]` viram `[0,10000]`.

Enquanto grava os vetores, o build calcula também:

```c
bbox_min[c][j]
bbox_max[c][j]
```

para cada cluster e dimensão. Essa bounding box representa o menor e maior valor de cada dimensão dentro do cluster. O runtime usa isso para podar clusters: se a menor distância possível da query até a caixa do cluster já é pior que o pior candidato atual, nenhum ponto daquele cluster pode entrar no top-5.

Essa poda é exata. Ela não muda o resultado dentro dos clusters escolhidos, apenas evita escanear clusters que matematicamente não podem melhorar os candidatos atuais.

---

## 11. Formato do `index.bin` IVF6

O arquivo é gravado por:

```c
write_index(...)
```

A ordem dos blocos é:

```text
magic:      4 bytes  -> "IVF6"
n:          uint32_t -> número de vetores
k:          uint32_t -> 2048
d:          uint32_t -> 14
stride:     uint32_t -> 14
scale:      float    -> 10000.0
centroids:  K * 14 floats
bbox_min:   K * 14 int16_t
bbox_max:   K * 14 int16_t
offsets:    K+1 uint32_t
vectors:    N * 14 int16_t, row-major no arquivo
labels:     N bytes
orig_ids:   N uint32_t
```

O formato ainda mantém `labels` separado de `orig_ids` por compatibilidade com a estrutura original do índice. Porém, no runtime, o loader compacta label e id em um único `uint32_t` e reorganiza os vetores para AoSoA16. Assim, o formato em disco permanece simples/compatível, enquanto a representação em memória fica especializada para o scan.

---

# Parte II — startup da API

## 12. Inicialização em `main.c`

O `main` faz uma sequência direta:

```c
config_load();
config_print();
http_responses_init();
mcc_risk_load(...);
dataset_load_index(...);
server_run_forever();
```

Se `WORKERS > 1`, ele faz `fork`, mas nos seus testes o normal é `WORKERS=1` por API. Como você roda duas APIs atrás do LB, isso evita competição interna desnecessária dentro do mesmo processo.

---

## 13. Configuração por ambiente

`config_load` lê variáveis de ambiente. As mais importantes para a busca são:

```text
IVF_NPROBE
IVF_RETRY_EXTRA
RETRY_ON_BOUNDARY
APPROVE2_EXTRA / APPROVE2_GAP
DENY3_EXTRA / DENY3_GAP
```

Na configuração atual que você vinha usando para o melhor resultado, a ideia é:

```text
IVF_NPROBE=8
IVF_RETRY_EXTRA=16
APPROVE2_EXTRA=0
DENY3_EXTRA=0
```

Ou seja, busca base em 8 clusters, retry pequeno em caso de fronteira, e sem deep scan extra.

As configurações de transporte também importam:

```text
LISTEN_TCP=0
UDS_PATH=/sockets/apiN.sock
IOURING_QD
ACCEPT_SQES
BACKLOG
IOURING_SQPOLL
```

Com `LISTEN_TCP=0`, a API escuta em Unix Domain Socket. O LB fala com as APIs por arquivo de socket, evitando TCP interno.

---

## 14. Respostas HTTP pré-montadas

`http_responses_init` cria, no startup, seis respostas HTTP possíveis para os scores:

```text
frauds=0 -> approved true,  score 0.0000
frauds=1 -> approved true,  score 0.2000
frauds=2 -> approved true,  score 0.4000
frauds=3 -> approved false, score 0.6000
frauds=4 -> approved false, score 0.8000
frauds=5 -> approved false, score 1.0000
```

No hot path, depois da busca, o servidor só faz:

```c
set_response(c, resp_score[frauds], resp_score_len[frauds], 0);
```

Não há `snprintf` por request, não há alocação e não há serialização JSON dinâmica. Isso é uma otimização simples e muito efetiva.

---

## 15. Carregamento da tabela MCC

`mcc_risk_load` inicializa uma tabela de 10.000 posições:

```c
static float g_mcc_risk_by_code[10000];
```

Cada MCC de quatro dígitos vira um índice inteiro, como `5912`, `7802`, etc. Se o arquivo `mcc_risk.json` não abre, o código usa defaults embutidos. Se abre, faz um parser simples procurando chaves numéricas de quatro dígitos e valores float.

No runtime, a busca do risco é O(1):

```c
float mcc_risk_get_code(int code) {
    if ((unsigned)code >= 10000) return 0.5f;
    return g_mcc_risk_by_code[code];
}
```

Isso evita hash map, strings ou JSON durante cada request.

---

## 16. Carregamento do `index.bin`

O loader está em `dataset_load_index`. Ele ainda lê o mesmo formato em disco, `IVF6`, mas a representação em memória mudou de forma importante na última versão. O arquivo continua compatível com o `build_index` atual; a otimização acontece no startup, quando o loader reorganiza os vetores para um layout mais amigável ao AVX2.

A validação inicial confere:

```text
magic == IVF6
k == IVF_CLUSTERS
D == 14
stride == 14
scale == 10000.0
```

Isso impede que a API rode com um índice incompatível. O detalhe importante é que `IVF_CLUSTERS` ainda é uma constante de compilação. Se você gerar um índice com K diferente, precisa recompilar o runtime com a mesma constante.

### 16.1 Centróides padded para 16 floats

O arquivo guarda centróides com 14 floats. O loader cria:

```c
float *centroids16; // K * DIM_PAD
```

`DIM_PAD=16`. As posições 14 e 15 são zero. Isso permite carregar cada centróide com dois loads AVX de 8 floats, sem tratar caso especial para 14 dimensões. O ranking dos centróides continua sendo feito no espaço float normalizado, enquanto o scan dos vetores de referência usa `int16`.

### 16.2 Bounding boxes

O loader lê `bbox_min` e `bbox_max` em arrays alinhados. Eles são usados na busca para pular clusters que não podem melhorar o top-k atual. Essa poda é exata: se a menor distância possível entre a query e a bounding box do cluster já é pior que o pior candidato atual, nenhum ponto daquele cluster pode entrar no top-5.

### 16.3 Offsets lógicos de cluster

O arquivo traz `offsets[K+1]`. O loader converte para:

```c
cluster_start[c]
cluster_end[c]
```

Esses dois arrays preservam o intervalo lógico de cada cluster no `index.bin`. Eles ainda representam a quantidade real de pontos por cluster, sem padding.

### 16.4 Conversão row-major do arquivo para AoSoA16 no runtime

O arquivo grava vetores como row-major:

```text
ponto0: dim0, dim1, ..., dim13
ponto1: dim0, dim1, ..., dim13
...
```

Versões anteriores do runtime convertiam isso para SoA global:

```text
dim0[N]
dim1[N]
...
dim13[N]
```

A versão atual vai além: ela converte para **AoSoA16 por cluster**, isto é, um layout de blocos de 16 pontos dentro de cada cluster:

```text
cluster C:
  bloco 0:
    dim0[16]
    dim1[16]
    ...
    dim13[16]

  bloco 1:
    dim0[16]
    dim1[16]
    ...
    dim13[16]
```

No código, isso aparece como:

```c
#define AOSOA_LANES 16
int16_t *vec_blocks;
uint32_t *packed_ids;
uint8_t *block_valid;
int cluster_block_start[IVF_CLUSTERS];
int cluster_block_end[IVF_CLUSTERS];
```

A memória física dos vetores fica organizada como:

```text
block -> dim -> lane
```

Assim, quando o AVX2 vai calcular a distância de 16 pontos, os 16 valores de cada dimensão daquele bloco estão juntos e alinhados. Isso melhora localidade em L1/L2, reduz saltos entre arrays e conversa melhor com `_mm_load_si128` e com o prefetch do scan.

### 16.5 Padding por cluster e `block_valid`

Cada cluster é dividido em blocos de 16 lanes. Se o cluster não tem tamanho múltiplo de 16, o último bloco é parcialmente válido. Em vez de misturar caminho vetorial com muitos tails escalares, o loader cria:

```c
block_valid[b]
```

Esse campo diz quantos lanes reais existem no bloco: de 1 a 16. Os lanes de padding não participam da resposta. O scan usa `block_valid` para consumir somente os pontos reais do último bloco.

Isso preserva o resultado lógico e reduz branches/tails no hot path, porque a unidade natural de trabalho passa a ser o bloco de 16 pontos.

### 16.6 Compactação label + id no mesmo layout do bloco

O arquivo guarda labels e ids separados. O runtime transforma em:

```text
packed_id = orig_id | (label << 31)
```

Ou seja:

```text
bit 31      -> label, 1 para fraud, 0 para legit
bits 0..30  -> orig_id
```

Na versão atual, `packed_ids` também segue o layout por bloco:

```text
packed_ids[block][lane]
```

Isso evita carregar um array separado de labels no hot path. O código só carrega `packed_ids` quando a distância calculada tem chance real de entrar no top-k.

### 16.7 Alinhamento, `madvise` e prefault

Os blocos grandes são alocados com alinhamento forte, incluindo alinhamento de 2 MB para os buffers principais. Depois de carregar e reorganizar o índice, o loader chama `madvise` com hints como `MADV_HUGEPAGE` e `MADV_WILLNEED`. Em seguida, faz um prefault real:

```c
for cada página de 4096 bytes:
    ler um byte
```

Isso força o kernel a mapear/tocar as páginas quentes antes de a API aceitar tráfego. A meta é evitar page faults durante o teste, porque page fault no meio de uma request aparece no p99.

---

## 17. Modelo de servidor

O servidor está em `iouring_server.c`. Ele usa `liburing` diretamente. Em vez de usar Nginx, Kestrel, epoll com framework ou qualquer runtime maior, ele implementa um loop HTTP mínimo.

Cada conexão é representada por:

```c
typedef struct {
    int fd;
    int used;
    int close_after_write;
    char req_buf[REQ_BUF_SIZE];
    size_t req_len;
    const char *res_ptr;
    size_t res_len;
    size_t res_sent;
} conn_t;
```

O pool tem tamanho fixo:

```c
#define MAX_CONNS 256
#define REQ_BUF_SIZE 2048
```

Não existe `malloc` por conexão no hot path. As conexões são pegas de uma stack de índices livres.

---

## 18. Transporte: UDS ou TCP

Se `LISTEN_TCP=0`, o servidor cria um Unix Domain Socket:

```c
socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)
bind(... UDS_PATH ...)
listen(...)
```

Com `UNLINK_UDS=1`, ele remove o arquivo antigo antes de dar bind. Isso evita erro de “address already in use” se o processo anterior deixou o socket no volume.

Se `LISTEN_TCP=1`, cria socket TCP. No seu setup com LB interno, o UDS tende a ser melhor.

---

## 19. Operações no io_uring

O código usa três tipos de operação:

```text
OP_ACCEPT
OP_READ
OP_WRITE
```

O `user_data` do io_uring guarda:

```text
tipo da operação + índice da conexão
```

Isso é mais seguro que guardar ponteiro cru, porque evita problemas de truncamento/endereços em ambientes diferentes.

A cada accept bem-sucedido, o servidor aloca uma `conn_t` e agenda um read. A cada read, ele acumula bytes em `req_buf`. Quando a requisição completa chega, processa. A cada write completo, se a conexão for keep-alive, reseta a conexão e agenda novo read.

---

## 20. Parser HTTP mínimo

A função `try_process_request` faz o parsing HTTP:

```text
1. procura "\r\n\r\n" para achar fim dos headers;
2. se for GET /ready, responde pronto;
3. se for POST /fraud-score, procura Content-Length;
4. espera o corpo completo;
5. chama vectorizer_build;
6. chama ivf_search_fraud_votes;
7. escolhe resp_score[frauds].
```

O `Content-Length` é parseado por uma função manual simples, sem `strtol`, para reduzir overhead. O corpo é terminado com `\0` temporariamente para facilitar o parser de JSON.

O caminho de request não deve imprimir por requisição. Durante os testes, `printf + fflush` serviu como diagnóstico de pacing/backpressure, mas não é uma otimização confiável: em uma máquina pode suavizar bursts e em outra pode virar gargalo de stdout do Docker. A versão atual mantém o hot path sem log por request e deixa o controle de burst para o LB, para `CQE_BATCH_LIMIT` e para os parâmetros de fila/conexão.

---

# Parte IV — vetorização da requisição

## 21. Parser JSON por ranges

O `vectorizer.c` não usa biblioteca JSON. Ele usa funções pequenas para procurar literais e ranges:

```c
find_lit_range
object_range_lit
json_number_lit
json_bool_lit
json_string_view_lit
array_contains_string_view_lit
```

A primeira etapa localiza os objetos principais:

```text
"transaction"
"customer"
"merchant"
"terminal"
```

Depois extrai os campos de cada objeto. O parser é tolerante a espaços e quebras, mas não pretende ser um JSON parser geral. Ele é especializado no payload do desafio.

---

## 22. Datas e horários

O parser de ISO timestamp é manual. Ele extrai:

```text
year, month, day, hour, minute, second
```

A função `days_from_civil` converte data civil para dias desde epoch. A partir disso:

```text
hour_of_day = hora / 23
day_of_week = dia_da_semana / 6
```

O weekday usa:

```c
int w = (days + 3) % 7;
```

para obter segunda como 0 e domingo como 6, como a documentação espera.

Para `last_transaction`, o código calcula:

```c
minutes_between_abs_epoch(requested_time.epoch, last_time.epoch)
```

ou seja, a diferença absoluta em minutos. Se `last_transaction` é `null` ou não é objeto, mantém:

```text
minutes_since_last_tx = -1
km_from_last_tx = -1
```

---

## 23. Merchant conhecido ou desconhecido

A dimensão 11 é `unknown_merchant`: 1 se o merchant atual não está em `customer.known_merchants`, 0 se está.

O código pega `merchant.id` como uma view de string e procura dentro do array `known_merchants`. Há um detalhe preservado explicitamente:

```c
if (merchant_id_cmp.len > 63) merchant_id_cmp.len = 63;
```

O comentário diz que isso mantém comportamento anterior de um buffer de 64 bytes, onde ids maiores eram truncados para 63 bytes antes da comparação. Esse tipo de detalhe é importante porque pequenas mudanças podem alterar o vetor final e reintroduzir falsos.

---

## 24. Construção final do vetor

No final de `vectorizer_build`, as 14 dimensões são preenchidas:

```c
q[0]  = clamp01(amount / amount_divisor);
q[1]  = clamp01(installments / installments_divisor);
q[2]  = amount_vs_avg;
q[3]  = hour / 23.0f;
q[4]  = weekday / 6.0f;
q[5]  = minutes_since_last_tx;
q[6]  = km_from_last_tx;
q[7]  = km_from_home / km_divisor;
q[8]  = tx_count_24h / tx24h_divisor;
q[9]  = is_online ? 1 : 0;
q[10] = card_present ? 1 : 0;
q[11] = unknown_merchant;
q[12] = mcc_risk;
q[13] = merchant_avg_amount / merchant_amount_divisor;
```

Os divisores vêm de variáveis de ambiente, com defaults compatíveis com a documentação:

```text
AMOUNT_DIVISOR=10000
INSTALLMENTS_DIVISOR=12
TX24H_DIVISOR=20
KM_DIVISOR=1000
MERCHANT_AMOUNT_DIVISOR=10000
```

---

# Parte V — busca vetorial

## 25. Entrada da busca

A busca começa em:

```c
int ivf_search_fraud_votes(const float q_float[DIM])
```

Ela recebe o vetor float da requisição. O primeiro passo é quantizar a query para `int16` exatamente como o índice foi quantizado:

```c
q[j] = quantize_fixed(q_float[j]);
q16[j] = (float)q[j] / FIX_SCALE;
```

O array `q` é usado no scan inteiro. O array `q16` volta para float normalizado e é usado apenas para rankear centróides, porque os centróides foram gravados em float.

---

## 26. Escolha dos clusters IVF

A função:

```c
select_probe_clusters(q16, nprobe, clusters)
```

calcula a distância da query para todos os 2048 centróides. Para cada centróide, usa:

```c
centroid_sqdist16(q16, c)
```

Quando compilado com AVX2, essa função carrega 16 floats da query e 16 floats do centróide com `_mm256_load_ps`, calcula diferença e quadrado em dois blocos de 8, soma e reduz.

A seleção dos melhores clusters é feita por inserção ordenada em um array pequeno. Para `nprobe=8`, isso evita ordenar 2048 valores com `qsort`. O custo é O(K * nprobe), mas `nprobe` é pequeno.

A escolha dos clusters é aproximada: clusters com centróides mais próximos são os mais prováveis de conter os vizinhos reais. O índice pesado no build foi criado justamente para fazer isso funcionar com poucos probes.

---

## 27. Top-5 ou top-6 adaptativo

O código pode manter 5 ou 6 candidatos:

```c
const int need_gap = ((approve2_extra > 0 && approve2_gap > 0) ||
                      (deny3_extra > 0 && deny3_gap > 0));
const int keep = need_gap ? 6 : 5;
```

Se deep scan por gap está desligado, usa top-5. Isso é mais barato e suficiente para calcular o score final.

Se deep scan estiver ligado, usa top-6 para calcular:

```text
gap = distância do 6º - distância do 5º
```

Esse gap serve para identificar casos ambíguos, onde o 5º e o 6º vizinhos estão muito próximos.

No seu estado atual, como `APPROVE2_EXTRA=0` e `DENY3_EXTRA=0`, o caminho normal usa top-5.

---

## 28. Estrutura dos candidatos

A busca mantém arrays fixos:

```c
uint64_t best_d[SEARCH_KEEP];
uint8_t  best_l[SEARCH_KEEP];
uint32_t best_id[SEARCH_KEEP];
```

O comparador segue a ideia:

```text
melhor se distância menor;
se empatar, orig_id menor.
```

Isso é importante para determinismo. Se dois vetores têm exatamente a mesma distância quantizada, o id original decide.

A inserção no top-k usa:

```c
try_insert_topN(...)
```

Ela só insere quando o candidato é melhor que o pior candidato atual. Depois recalcula o índice do pior. Como `k` é 5 ou 6, essa abordagem com array fixo é mais rápida que heap.

---

## 29. Poda por bounding box

Antes de escanear um cluster, `scan_probe_slice` chama:

```c
bbox_may_improve_i16(q, c, worst_d)
```

A função calcula a menor distância possível entre a query e a caixa do cluster. Em cada dimensão:

```text
se q está dentro [min,max], contribuição é 0;
se q está abaixo de min, usa min - q;
se q está acima de max, usa q - max.
```

Se a soma parcial já passou de `worst_d`, retorna 0 e o cluster é ignorado. Isso é uma poda exata: se até a menor distância possível da caixa é pior que o pior top-5, nenhum ponto real do cluster pode melhorar o resultado.

A ordem das dimensões na bbox é a mesma ordem usada no scan:

```text
5, 6, 2, 0, 7, 8, 11, 12, 9, 10, 1, 13, 3, 4
```

Essa ordem foi escolhida para tentar acumular diferenças discriminantes cedo e podar mais rápido.

---

## 30. Scan scalar

O caminho scalar agora escaneia clusters no layout AoSoA16, não mais um range linear global. A função conceitual é:

```c
scan_cluster_scalar(c, q, best_d, best_l, best_id, ...)
```

Ela percorre os blocos do cluster:

```text
for b in cluster_block_start[c] .. cluster_block_end[c]:
    valid = block_valid[b]
    para cada lane real do bloco:
        calcula distância
```

A distância continua sendo exatamente a mesma soma de 14 dimensões. A diferença é o layout dos dados: cada bloco contém as 14 dimensões de até 16 pontos. O scalar usa early-exit dimensão por dimensão:

```c
dist += sqdiff_i16(...);
if (dist > worst_d) continue;
```

Isso é eficiente quando já existe um top-5 bom. Muitos pontos ruins são descartados antes de calcular as 14 dimensões. Só depois de calcular a distância final é que o código carrega o `packed_id` e extrai label/id. Isso evita tocar o array de ids para candidatos que nunca poderiam entrar.

A ordem de avaliação das dimensões também foi escolhida para tentar acumular diferenças úteis mais cedo:

```text
5, 6, 2, 0, 7, 8, 11, 12, 9, 10, 1, 13, 3, 4
```

A ordem da soma não muda a distância final, mas aumenta a chance de descartar cedo um ponto ruim.

---

## 31. Scan AVX2 no layout AoSoA16

Quando compilado com AVX2, a função usada é:

```c
scan_cluster_avx2(...)
```

Ela processa um bloco AoSoA16 por vez. Cada bloco representa até 16 pontos do mesmo cluster. Internamente, o código trabalha em duas metades de 8 lanes, porque `_mm256_cvtepi16_epi32` expande 8 `int16_t` para 8 `int32_t` por vez.

A memória do bloco é organizada assim:

```text
blk + dim * 16 + lane
```

Então, para carregar os 16 valores da dimensão 5 daquele bloco, o scan lê:

```text
blk[5 * 16 + 0..15]
```

Essa é a razão do layout AoSoA16: a unidade natural do scan AVX2 é exatamente “16 pontos de um cluster”. Em vez de buscar cada dimensão em arrays globais diferentes, o bloco concentra as dimensões usadas pelo scan em uma região pequena e alinhada de memória.

A acumulação é em `int32`, não `int16`. Isso é necessário porque uma única diferença pode chegar a 20000, e `20000² = 400.000.000`, muito acima de `int16`. O pior caso teórico das 14 dimensões fica perto de 2 bilhões, ainda dentro de `int32`.

O AVX2 também aplica early-exit por fases:

```text
fase 1: dimensões 5,6,2,0
fase 2: + 7,8,11,12
fase 3: + 9,10,1,13
fase 4: + 3,4
```

Depois das primeiras fases, se todos os lanes já são piores que `worst_d`, o bloco é descartado sem terminar o cálculo. Isso imita o early-exit scalar, mas em SIMD.

O consumo dos candidatos também evita tocar memória desnecessária. Primeiro o código compara a distância calculada contra o pior candidato atual. Só se a distância puder entrar no top-k é que ele carrega `packed_ids[lane]`, separa `orig_id` e `label`, e tenta inserir o candidato.

Há prefetch para blocos futuros e para `packed_ids`, tentando trazer o próximo trecho do cluster para cache antes de ele ser necessário.

---

## 32. Retry de fronteira

Depois de escanear os `NPROBE` clusters iniciais, a busca resume os candidatos:

```c
frauds = summarize_topN(...)
```

Se o resultado não é fronteira, retorna. Fronteira significa:

```text
frauds == 2 ou frauds == 3
```

Esses são os casos onde um vizinho trocado muda a decisão.

Se `RETRY_ON_BOUNDARY=1` e o resultado está na fronteira, o código seleciona mais clusters:

```c
selected_total = nprobe + ivf_retry_extra
```

Com a configuração atual:

```text
nprobe = 8
retry_extra = 16
selected_total = 24
```

Ele então escaneia apenas a fatia nova:

```text
clusters[8..23]
```

Isso evita reprocessar os 8 clusters iniciais.

Há suporte para deep scan assimétrico em `2/5` e `3/5`, usando `APPROVE2_EXTRA` e `DENY3_EXTRA`, mas no seu melhor setup eles estão desligados. O código continua preparado para religá-los se um teste futuro voltar a apresentar falsos.

---

## 33. Cálculo final do score

A busca retorna apenas o número de vizinhos fraud no top-5:

```c
return frauds;
```

O servidor então escolhe:

```c
resp_score[frauds]
```

O score e o approved já estão pré-montados. Isso significa que a decisão final é:

```text
frauds = 0,1,2 -> approved true
frauds = 3,4,5 -> approved false
```

Exatamente a regra `fraud_score < 0.6`.

---

# Parte VI — por que as decisões de performance existem

## 34. Por que C

O código precisa controlar memória, syscall, buffers, SIMD e layout de dados. C permite:

```text
- alocação alinhada;
- AVX2 intrinsics;
- io_uring direto;
- arrays fixos;
- zero runtime/GC;
- controle fino sobre structs e buffers.
```

Em um orçamento de 1 CPU e p99 em milissegundos, esse controle importa mais que ergonomia.

---

## 35. Por que IVF e não busca exata

A busca exata em 3 milhões de vetores exigiria comparar cada request contra todos os pontos. Mesmo com AVX2, isso seria caro demais para p99 sub-1ms.

IVF troca exatidão global por uma hipótese: os vizinhos relevantes devem estar nos clusters cujos centróides estão mais próximos da query. O build pesado melhora essa hipótese.

A solução funciona porque o dataset e a massa de teste permitiram uma combinação boa:

```text
K=2048
NPROBE=8
RETRY_EXTRA=16
índice treinado pesado
```

Essa combinação chegou a 0 FP / 0 FN nos seus testes, sem deep scan.

---

## 36. Por que `int16`

Cada referência em float teria:

```text
14 * 4 bytes = 56 bytes
3.000.000 refs -> 168 MB
```

Só isso já estouraria a memória se duplicado nas duas APIs. Em `int16`:

```text
14 * 2 bytes = 28 bytes
3.000.000 refs -> 84 MB
```

Além da memória menor, o scan inteiro é mais rápido. A distância vira soma de quadrados de inteiros.

---

## 37. Por que AoSoA16 em vez de só SoA

Em row-major, um ponto inteiro fica contíguo:

```text
ponto0: dim0, dim1, ..., dim13
```

Isso é ruim para SIMD, porque o AVX2 quer comparar a mesma dimensão de vários pontos ao mesmo tempo. O SoA global melhorou isso:

```text
dim5[p0], dim5[p1], dim5[p2], ...
```

A versão atual usa um meio-termo mais específico para o padrão real da busca: **AoSoA16 por cluster**. A busca não varre o dataset inteiro; ela varre clusters selecionados. Portanto, faz sentido organizar a memória por blocos de 16 pontos dentro de cada cluster:

```text
cluster C, bloco B:
  dim0[16]
  dim1[16]
  ...
  dim13[16]
```

Esse layout reduz a distância física entre os dados que o AVX2 precisa para processar um bloco. Ele também reduz tails escalares, porque cada cluster é dividido em blocos de 16 e o último bloco carrega `block_valid` para indicar quantos lanes são reais.

O resultado lógico não muda. Os mesmos pontos são escaneados, as mesmas distâncias são somadas e o mesmo desempate por `orig_id` é aplicado. O que muda é a forma como o runtime atravessa a memória.

---

## 38. Por que bbox pruning

Mesmo depois que um cluster foi escolhido pelo centróide, nem sempre ele pode melhorar o top-5 atual. A bounding box permite uma prova barata. Se a query está longe da caixa do cluster, o cluster inteiro pode ser ignorado.

Isso reduz p99 porque clusters ruins, principalmente em retries, podem ser descartados sem varrer milhares de pontos.

---

## 39. Por que prefault

O índice tem dezenas de MB. Se as páginas forem carregadas sob demanda durante as primeiras requisições, algumas requests pagam page fault. Isso aparece na cauda.

O loader tenta pagar esse custo no startup:

```text
madvise + leitura de um byte por página
```

Assim, quando o servidor começa a aceitar tráfego, a maior parte dos dados quentes já está mapeada.

---

## 40. Por que o LB e os batches mudam tanto o p99

Você observou que `printf + fflush` por request melhorava p99 em uma máquina e piorava em outra. Isso revelou que o sistema é sensível a pacing. O log não torna a busca mais rápida; ele altera scheduling e backpressure.

O mesmo raciocínio vale para o LB:

```text
ACCEPT_BATCH alto -> bursts maiores -> filas maiores -> p99 pior
MAX_CONNS alto    -> mais concorrência em voo -> mais pressão
BUF_SIZE alto     -> mais memória/cache por conexão
```

Ao reduzir `ACCEPT_BATCH`, `MAX_CONNS` e `BUF_SIZE`, o LB passa a impor backpressure mais suave. Isso pode reduzir p99 mesmo que a busca em si não mude.

---

# Parte VII — pontos delicados e invariantes

## 41. Coisas que não podem mudar sem risco de falso

O código depende de vários detalhes para manter o resultado:

```text
- ordem das 14 dimensões;
- normalização e divisores;
- last_transaction null -> -1 nas dimensões 5 e 6;
- quantização por arredondamento em FIX_SCALE=10000;
- mcc_risk por código de 4 dígitos;
- desempate por orig_id;
- threshold approved = fraud_score < 0.6;
- formato IVF6 compatível com K=2048;
- mesmas variáveis de busca usadas nos testes.
```

Mudanças aparentemente pequenas no parser decimal, arredondamento, ordem de desempate ou seleção de clusters podem reintroduzir FP/FN.

---

## 42. Onde o p99 nasce hoje

Pelo estado atual do código, o p99 pode vir de quatro lugares:

```text
1. busca vetorial: clusters grandes, retry, cache miss;
2. parser/vetorização: strtof, memmem, parsing de JSON;
3. I/O: LB, UDS, io_uring, batches, backpressure;
4. ambiente: CPU quota, throttling, page faults, cache da máquina.
```

Como você já chegou a 0 FP / 0 FN, o problema restante é quase todo latência sistêmica e cauda de scan.

---

## 43. Como medir com precisão

Para saber onde atacar, a API deveria idealmente agregar estatísticas sem imprimir por request:

```text
total_requests
base_only
boundary_retry
clusters_scanned_total
points_scanned_total
bbox_skipped_clusters
parse_ns_total
centroid_ns_total
scan_ns_total
write_ns_total
p99 interno da API
```

E, no Docker, medir:

```text
cpu.stat dos containers: throttling
memory.current/memory.events: pressão de memória
page faults
perf stat: cache misses, cycles, instructions, context switches
```

A diferença entre p99 interno da API e p99 externo do teste mostra se o gargalo está dentro da busca ou na camada LB/scheduler.

---

# Conclusão

Este backend é uma solução de latência extrema para um problema de busca vetorial. O desafio pede uma decisão baseada em k-NN de 5 vizinhos sobre vetores de 14 dimensões. O código transforma isso em uma arquitetura de duas fases: primeiro, um build offline caro gera um índice IVF6 com centróides bem treinados, vetores quantizados, bounding boxes e ranges por cluster; depois, o runtime carrega esse índice em um layout de memória otimizado e responde cada request com o mínimo de trabalho possível.

O fluxo completo é:

```text
references.json.gz
  -> build_index
  -> k-means++ com restarts e refine
  -> clusters IVF
  -> quantização int16
  -> bbox por cluster
  -> index.bin IVF6

startup da API
  -> carrega config
  -> pré-monta respostas HTTP
  -> carrega MCC risk
  -> carrega index.bin IVF6
  -> converte vetores row-major para AoSoA16 por cluster
  -> compacta label no orig_id
  -> calcula blocos/padding/block_valid
  -> prefault/madvise
  -> sobe io_uring em UDS

request POST /fraud-score
  -> parser HTTP mínimo
  -> parser JSON especializado
  -> vetor float[14]
  -> quantização int16
  -> rank de centróides
  -> scan dos clusters IVF selecionados
  -> bbox pruning
  -> scan AoSoA16 com AVX2/scalar
  -> top-5 por distância/id
  -> fraud_count
  -> resposta HTTP pré-montada
```

O código é cheio de escolhas que parecem pequenas, mas têm motivo: `int16` para caber em memória, AoSoA16 por cluster para SIMD/cache, top-k fixo em vez de heap, resposta pré-montada para não serializar JSON, UDS para evitar TCP interno, `io_uring` para reduzir overhead, prefault para evitar page faults e build pesado para permitir menos probes em runtime.

O ponto mais importante é que o resultado atual não vem de uma única otimização. Ele vem da combinação entre índice bom, quantização estável, busca IVF controlada, runtime enxuto e controle de burst no LB. Isso explica por que o mesmo código pode variar entre máquinas: quando o algoritmo já está no limite de sub-milissegundo, CPU quota, Docker, cache, page fault e pacing passam a ter peso tão grande quanto o próprio scan vetorial.
