# Rinha de Backend 2026 — Detecção de Fraude em C

Backend em **C** para a **Rinha de Backend 2026**, focado em latência de cauda baixa, pouca alocação em runtime, controle fino de memória e busca vetorial otimizada para o endpoint `POST /fraud-score`.

A solução recebe uma transação em JSON, transforma esse payload em um vetor de **14 dimensões**, consulta um índice vetorial **IVF6** pré-processado a partir do dataset de referências e retorna uma decisão baseada nos **5 vizinhos mais próximos** encontrados.

```json
{"approved":true,"fraud_score":0.4000}
```

A implementação não usa framework web, não usa biblioteca JSON genérica no caminho quente e não calcula regras de fraude fixas. A decisão vem de similaridade: a transação nova é comparada contra exemplos anteriores rotulados.

---

## Sumário

- [Visão geral](#visão-geral)
- [Arquitetura do desafio](#arquitetura-do-desafio)
- [Regra de classificação](#regra-de-classificação)
- [Fluxo completo](#fluxo-completo)
- [Vetor de 14 dimensões](#vetor-de-14-dimensões)
- [Geração do `index.bin`](#geração-do-indexbin)
- [Formato IVF6](#formato-ivf6)
- [Carregamento do índice](#carregamento-do-índice)
- [Layout AoSoA16](#layout-aosoa16)
- [Busca IVF em runtime](#busca-ivf-em-runtime)
- [Servidor HTTP com `io_uring`](#servidor-http-com-iouring)
- [Variáveis de ambiente](#variáveis-de-ambiente)
- [Build e execução](#build-e-execução)
- [Tuning de performance](#tuning-de-performance)
- [Estrutura dos arquivos](#estrutura-dos-arquivos)

---

## Visão geral

A ideia central é gastar o máximo possível **antes** do startup, durante a geração do índice, para que o processo da API faça o mínimo possível em cada requisição.

```text
references.json.gz
      │
      │ build offline caro
      ▼
┌────────────────────┐
│     build_index    │
│ k-means++ / IVF6   │
│ quantização int16  │
│ bounding boxes     │
└─────────┬──────────┘
          │
          ▼
   resources/index.bin
          │
          │ startup da API
          ▼
┌────────────────────┐
│   API C + io_uring │
│ carrega IVF6       │
│ converte p/ AoSoA16│
│ responde requests  │
└────────────────────┘
```

O runtime trabalha com:

- **C puro** no caminho quente;
- **`io_uring`** para accept/read/write;
- **Unix Domain Socket** por padrão atrás do balanceador;
- **índice IVF6** em memória;
- **vetores quantizados `int16`** com escala `10000`;
- **layout AoSoA16** por cluster para scan AVX2;
- **top-k fixo** em arrays pequenos;
- **respostas HTTP pré-montadas**;
- **sem `malloc` por request**.

---

## Arquitetura do desafio

A Rinha exige um balanceador na frente e pelo menos duas instâncias da API. O balanceador expõe a porta `9999`; as APIs podem falar com ele por Unix Domain Socket.

```text
                           HTTP :9999
┌──────────────┐        ┌────────────────┐
│ k6 / tester  │───────▶│ Load Balancer  │
└──────────────┘        │ tornado/HAProxy│
                        └───────┬────────┘
                                │
                 ┌──────────────┴──────────────┐
                 │                             │
          UDS /sockets/api1.sock        UDS /sockets/api2.sock
                 │                             │
                 ▼                             ▼
        ┌──────────────────┐          ┌──────────────────┐
        │      api1        │          │      api2        │
        │ C + io_uring     │          │ C + io_uring     │
        │ IVF6 + AoSoA16   │          │ IVF6 + AoSoA16   │
        └─────────┬────────┘          └─────────┬────────┘
                  │                             │
                  ▼                             ▼
        ┌──────────────────┐          ┌──────────────────┐
        │ resources/index  │          │ resources/index  │
        │ .bin carregado   │          │ .bin carregado   │
        │ em memória       │          │ em memória       │
        └──────────────────┘          └──────────────────┘
```

A aplicação em C implementa apenas a API. O balanceador pode ser `tornado`, HAProxy ou outro componente da submissão. O ponto importante é que a API foi desenhada para ficar atrás de um LB e escutar por UDS quando `LISTEN_TCP=0`.

---

## Regra de classificação

O desafio define que o resultado esperado é baseado em k-NN com `k=5` sobre vetores de 14 dimensões.

A regra é:

```text
1. transformar a transação em vetor q[14]
2. encontrar os 5 vizinhos mais próximos no dataset de referência
3. contar quantos desses 5 têm label fraud
4. fraud_score = frauds / 5
5. approved = fraud_score < 0.6
```

Como `k=5`, os resultados possíveis são discretos:

| Fraudes no top-5 | `fraud_score` | `approved` |
|---:|---:|:---|
| 0 | `0.0000` | `true` |
| 1 | `0.2000` | `true` |
| 2 | `0.4000` | `true` |
| 3 | `0.6000` | `false` |
| 4 | `0.8000` | `false` |
| 5 | `1.0000` | `false` |

No código, a busca retorna apenas `frauds`, um inteiro de `0` a `5`. A resposta HTTP já está pré-montada para cada valor.

---

## Fluxo completo

### Fluxo alto nível

```text
POST /fraud-score
      │
      ▼
┌─────────────────────────┐
│ io_uring recebe bytes   │
│ ACCEPT / READ           │
└───────────┬─────────────┘
            │
            ▼
┌─────────────────────────┐
│ Parser HTTP mínimo      │
│ - rota                  │
│ - Content-Length        │
│ - body completo         │
└───────────┬─────────────┘
            │
            ▼
┌─────────────────────────┐
│ vectorizer_build()      │
│ JSON -> float q[14]     │
└───────────┬─────────────┘
            │
            ▼
┌─────────────────────────┐
│ ivf_search_fraud_votes()│
│ float[14] -> int16[14]  │
│ rank de centróides      │
│ scan dos clusters       │
│ top-5                   │
└───────────┬─────────────┘
            │
            ▼
┌─────────────────────────┐
│ frauds = 0..5           │
│ escolhe resp_score[n]   │
└───────────┬─────────────┘
            │
            ▼
       HTTP 200 OK
```

### Caminho quente em uma request válida

```text
recv
 │
 ▼
procura "\r\n\r\n"
 │
 ▼
parse Content-Length
 │
 ▼
body JSON completo
 │
 ▼
extrai campos necessários
 │
 ▼
float q[14]
 │
 ▼
quantize_fixed() -> int16 q[14]
 │
 ▼
calcula distância para 2048 centróides
 │
 ▼
seleciona top IVF_NPROBE clusters
 │
 ▼
scan AoSoA16 dos blocos de 16 pontos
 │
 ▼
se score 2/5 ou 3/5, faz retry_extra
 │
 ▼
frauds no top-5
 │
 ▼
write resposta pré-montada
```

---

## Vetor de 14 dimensões

O arquivo `vectorizer.c` transforma o JSON em `float q[14]`. O parser é manual e especializado para o schema do desafio.

```text
JSON
 │
 ├── transaction
 │   ├── amount
 │   ├── installments
 │   └── requested_at
 │
 ├── customer
 │   ├── avg_amount
 │   ├── tx_count_24h
 │   └── known_merchants
 │
 ├── merchant
 │   ├── id
 │   ├── mcc
 │   └── avg_amount
 │
 ├── terminal
 │   ├── is_online
 │   ├── card_present
 │   └── km_from_home
 │
 └── last_transaction opcional
     ├── timestamp
     └── km_from_current
```

Dimensões:

| Índice | Feature | Origem | Regra |
|---:|---|---|---|
| `0` | amount | `transaction.amount` | `amount / AMOUNT_DIVISOR` |
| `1` | installments | `transaction.installments` | `installments / INSTALLMENTS_DIVISOR` |
| `2` | amount_vs_avg | `amount / customer.avg_amount` | `(amount / avg) / 10` |
| `3` | hour_of_day | `transaction.requested_at` | `hour / 23` |
| `4` | day_of_week | `transaction.requested_at` | `weekday / 6`, segunda = 0 |
| `5` | minutes_since_last_tx | `last_transaction.timestamp` | `minutes / 1440`; se ausente, `-1.0` |
| `6` | km_from_last_tx | `last_transaction.km_from_current` | `km / KM_DIVISOR`; se ausente, `-1.0` |
| `7` | km_from_home | `terminal.km_from_home` | `km / KM_DIVISOR` |
| `8` | tx_count_24h | `customer.tx_count_24h` | `tx_count_24h / TX24H_DIVISOR` |
| `9` | is_online | `terminal.is_online` | `1.0` ou `0.0` |
| `10` | card_present | `terminal.card_present` | `1.0` ou `0.0` |
| `11` | unknown_merchant | `known_merchants` + `merchant.id` | `1.0` se desconhecido |
| `12` | mcc_risk | `merchant.mcc` | tabela `mcc_risk.json` |
| `13` | merchant_avg_amount | `merchant.avg_amount` | `avg / MERCHANT_AMOUNT_DIVISOR` |

Quase todas as dimensões são limitadas a `[0, 1]`. A exceção importante é:

```text
last_transaction == null
  -> q[5] = -1.0
  -> q[6] = -1.0
```

Esse detalhe precisa ser preservado, porque faz parte da vetorização usada para gerar o dataset esperado.

---

## Geração do `index.bin`

O programa `build_index.c` é executado offline:

```bash
./build_index resources/references.json.gz resources/index.bin
```

Ele aceita `.json` plain ou `.json.gz`.

### Pipeline do build

```text
references.json.gz
      │
      ▼
┌─────────────────────────┐
│ parse streaming         │
│ lê vector[14] + label   │
└───────────┬─────────────┘
            │
            ▼
┌─────────────────────────┐
│ vectors float[N][14]    │
│ labels[N]               │
└───────────┬─────────────┘
            │
            ▼
┌─────────────────────────┐
│ k-means++               │
│ K = 2048                │
│ restarts                │
│ full refine             │
└───────────┬─────────────┘
            │
            ▼
┌─────────────────────────┐
│ atribuição final        │
│ ponto -> cluster        │
└───────────┬─────────────┘
            │
            ▼
┌─────────────────────────┐
│ ordena por cluster      │
│ depois distância centro │
└───────────┬─────────────┘
            │
            ▼
┌─────────────────────────┐
│ quantização int16       │
│ scale = 10000           │
│ bbox por cluster        │
└───────────┬─────────────┘
            │
            ▼
       index.bin IVF6
```

### Constantes do build

```c
#define DIM 14
#define IVF_K 2048
#define FIX_SCALE 10000.0f
```

`IVF_K` precisa bater com `IVF_CLUSTERS` do runtime.

### Defaults atuais do build pesado

O gerador atual prioriza qualidade do índice, não tempo de build:

| Variável | Default | Função |
|---|---:|---|
| `IVF_TRAIN_SAMPLE` | `N` inteiro | usa todo o dataset como amostra |
| `IVF_TRAIN_ITERS` | `60` | iterações de Lloyd/k-means |
| `IVF_FULL_REFINE_ITERS` | `3` | passagens finais no dataset inteiro |
| `IVF_RESTARTS` | `4` | treinos independentes; escolhe menor inertia |
| `IVF_SEED` | `42` | reprodutibilidade |
| `IVF_KMEANSPP` | `1` | inicialização k-means++ |

Comando explícito:

```bash
IVF_TRAIN_SAMPLE=3000000 \
IVF_TRAIN_ITERS=60 \
IVF_FULL_REFINE_ITERS=3 \
IVF_RESTARTS=4 \
IVF_SEED=42 \
IVF_KMEANSPP=1 \
./build_index resources/references.json.gz resources/index.bin
```

### Por que o build é pesado?

Porque centróides melhores reduzem o trabalho em runtime:

```text
centróides melhores
  -> vizinhos reais caem nos primeiros clusters
  -> menor IVF_NPROBE necessário
  -> menos retry
  -> menos pontos escaneados no p99
```

Esse custo é pago uma vez, antes do startup. O processo da API só lê `index.bin`.

---

## Formato IVF6

O arquivo gerado é binário e começa com magic `IVF6`.

```text
┌──────────────────────────────────────┐
│ magic: "IVF6"                        │
├──────────────────────────────────────┤
│ uint32_t n                           │ número de vetores
├──────────────────────────────────────┤
│ uint32_t k                           │ esperado 2048
├──────────────────────────────────────┤
│ uint32_t d                           │ esperado 14
├──────────────────────────────────────┤
│ uint32_t stride                      │ esperado 14
├──────────────────────────────────────┤
│ float scale                          │ esperado 10000.0
├──────────────────────────────────────┤
│ float centroids[k][14]               │ centróides IVF
├──────────────────────────────────────┤
│ int16_t bbox_min[k][14]              │ mínimo por dimensão
├──────────────────────────────────────┤
│ int16_t bbox_max[k][14]              │ máximo por dimensão
├──────────────────────────────────────┤
│ uint32_t offsets[k + 1]              │ ranges dos clusters
├──────────────────────────────────────┤
│ int16_t vectors[n][14]               │ row-major no disco
├──────────────────────────────────────┤
│ uint8_t labels[n]                    │ 0 legit, 1 fraud
├──────────────────────────────────────┤
│ uint32_t orig_ids[n]                 │ id original no references
└──────────────────────────────────────┘
```

O runtime valida:

```text
magic == IVF6
k == IVF_CLUSTERS
D == 14
stride == 14
scale == 10000.0
```

---

## Carregamento do índice

`dataset_load_index()` carrega o `index.bin` no startup.

A sequência é:

```text
abre index.bin
 │
 ▼
valida header IVF6
 │
 ▼
lê centroids[2048][14]
 │
 ▼
cria centroids16[2048][16]
 │
 ▼
lê bbox_min / bbox_max
 │
 ▼
lê offsets
 │
 ▼
calcula cluster_count e padded_start
 │
 ▼
aloca AoSoA16 2MB-aligned
 │
 ▼
lê vectors row-major e converte para AoSoA16
 │
 ▼
lê labels + orig_ids
 │
 ▼
compacta label no bit alto do orig_id
 │
 ▼
madvise + prefault
```

### Centroids16

O arquivo tem 14 dimensões por centróide. O runtime cria 16:

```text
centroid original: [d0 ... d13]
centroid runtime:  [d0 ... d13, 0, 0]
```

Isso permite rankear centróides com dois blocos AVX de 8 floats, sem caso especial para as duas dimensões finais ausentes.

### Packed ids

O arquivo guarda:

```text
labels[n]
orig_ids[n]
```

O runtime compacta em um único `uint32_t`:

```text
bit 31      -> label fraud
bits 0..30  -> orig_id
```

Diagrama:

```text
uint32_t packed_id
┌───────┬───────────────────────────────┐
│ bit31 │ bits 0..30                    │
├───────┼───────────────────────────────┤
│ label │ original id                   │
└───────┴───────────────────────────────┘
```

Isso reduz uma leitura de memória no hot path.

---

## Layout AoSoA16

A versão atual não mantém os vetores em SoA global. Ela converte o índice para **AoSoA16 por cluster**.

### Antes: row-major no disco

```text
vectors[n][14]

ponto 0: d0 d1 d2 ... d13
ponto 1: d0 d1 d2 ... d13
ponto 2: d0 d1 d2 ... d13
```

### Runtime atual: AoSoA16 por cluster

Cada cluster é dividido em blocos de 16 pontos. Dentro de cada bloco, as dimensões ficam agrupadas:

```text
cluster C
│
├── bloco 0 de 16 pontos
│   ├── dim0  [p0 p1 p2 ... p15]
│   ├── dim1  [p0 p1 p2 ... p15]
│   ├── dim2  [p0 p1 p2 ... p15]
│   │
│   └── dim13 [p0 p1 p2 ... p15]
│
├── bloco 1 de 16 pontos
│   ├── dim0  [p16 p17 ... p31]
│   ├── dim1  [p16 p17 ... p31]
│   └── ...
│
└── bloco N
```

Em memória linear:

```text
[cluster0 block0 dim0 lanes16]
[cluster0 block0 dim1 lanes16]
...
[cluster0 block0 dim13 lanes16]
[cluster0 block1 dim0 lanes16]
...
```

### Por que AoSoA16?

O scan AVX2 processa 16 pontos por vez. O layout foi escolhido para que, ao processar um bloco, todas as dimensões dos 16 pontos estejam próximas na memória.

```text
AVX2 quer isto:

query dim5  ───────┐
cluster dim5[16] ──┼──► 16 diferenças em paralelo
                   │
query dim6  ───────┤
cluster dim6[16] ──┼──► 16 diferenças em paralelo
                   │
...
```

### Padding por cluster

Cada cluster é arredondado para múltiplo de 16 pontos:

```text
cluster com 1465 pontos reais
  -> ocupa 1472 posições físicas
  -> 7 posições são padding
```

O runtime mantém:

```c
cluster_count[c]  // quantidade real
padded_start[c]   // início do cluster no layout AoSoA16
padded_n          // total físico com padding
```

O padding não entra no resultado porque o scan usa `cluster_count`, não o tamanho padded.

---

## Busca IVF em runtime

A função principal é:

```c
int ivf_search_fraud_votes(const float q_float[DIM]);
```

Ela retorna o número de fraudes no top-5.

### 1. Quantização da query

```text
float q[14]
  -> quantize_fixed()
  -> int16 q[14]
```

Exemplos:

```text
0.0000  ->      0
0.5000  ->   5000
1.0000  ->  10000
-1.0000 -> -10000
```

A distância é calculada como soma de quadrados inteiros:

```text
dist = Σ (q[i] - ref[i])²
```

### 2. Ranking dos centróides

A query também é convertida para `float` normalizado apenas para comparar com os centróides:

```text
q16[j] = q_int16[j] / 10000.0
```

Depois o código mede distância para os 2048 centróides e seleciona os melhores clusters.

```text
query
 │
 ├── dist(q, centroid 0)
 ├── dist(q, centroid 1)
 ├── ...
 └── dist(q, centroid 2047)
          │
          ▼
     top IVF_NPROBE clusters
```

A seleção usa um array pequeno ordenado, não `qsort` de todos os centróides.

### 3. Scan dos clusters

Para cada cluster selecionado:

```text
cluster id
 │
 ▼
pega padded_start + cluster_count
 │
 ▼
opcional: bbox pruning
 │
 ▼
scan_cluster_fast()
 │
 ▼
processa blocos AoSoA16
```

### 4. Bounding-box pruning

Cada cluster tem uma bounding box:

```text
bbox_min[c][dim]
bbox_max[c][dim]
```

Antes de escanear, o código calcula a menor distância possível entre a query e a caixa do cluster.

```text
query q
  │
  ▼
┌────────────────────────────┐
│ bbox do cluster            │
│ min/max por dimensão       │
└────────────────────────────┘
  │
  ▼
lower_bound_distance
```

Se essa distância mínima já é maior que o pior candidato atual do top-5, o cluster inteiro é pulado:

```text
lower_bound > worst_top5
  -> nenhum ponto do cluster pode melhorar
  -> skip cluster
```

Isso é uma poda exata. Não muda o resultado para o conjunto de clusters selecionados.

### 5. Scan AVX2 em blocos de 16

O scan vetorial usa AVX2 quando disponível.

```text
bloco AoSoA16

          lane0 lane1 lane2 ... lane15
 dim5  ->  v0    v1    v2        v15
 dim6  ->  v0    v1    v2        v15
 dim2  ->  v0    v1    v2        v15
 ...
```

A distância é acumulada em `int32` durante o bloco. Os vetores continuam `int16`; o acumulador não pode ser `int16`, porque `20000²` já passa de 32767.

### 6. Early-exit por fases

O código calcula as dimensões em fases:

```text
fase 1: 5, 6, 2, 0
fase 2: 7, 8, 11, 12
fase 3: 9, 10, 1, 13
fase 4: 3, 4
```

Depois de algumas fases, se todos os lanes do bloco já são piores que o pior candidato atual, o bloco é descartado.

```text
calcula fase 1
 │
 ├── todos os 16 lanes > worst? sim -> pula bloco
 │
 └── não -> calcula fase 2
             │
             ├── todos > worst? sim -> pula bloco
             └── não -> continua
```

A soma final continua sendo a mesma. Apenas a ordem do cálculo muda para descartar candidatos ruins mais cedo.

### 7. Top-5 / top-6

O código usa top-5 quando não há deep scan por gap ligado. Se `APPROVE2_EXTRA` ou `DENY3_EXTRA` forem ativados com gap, usa top-6 para medir margem entre o 5º e o 6º vizinho.

```text
normal:
  mantém top-5

modo gap:
  mantém top-6
  gap = dist6 - dist5
```

O desempate é determinístico:

```text
1. menor distância
2. se empatar, menor orig_id
```

### 8. Retry de fronteira

Após o scan inicial:

```text
frauds = quantidade de fraudes no top-5
```

Se `frauds` for 0, 1, 4 ou 5, a decisão é estável. Se for 2 ou 3, está na fronteira.

```text
0/5, 1/5 -> aprovado com folga
4/5, 5/5 -> negado com folga
2/5, 3/5 -> fronteira
```

Com `RETRY_ON_BOUNDARY=1`, o código expande a busca:

```text
primeira fase:
  clusters[0 .. IVF_NPROBE-1]

se fronteira:
  clusters[IVF_NPROBE .. IVF_NPROBE+IVF_RETRY_EXTRA-1]
```

Ele escaneia apenas a fatia nova, não reprocessa os clusters anteriores.

### 9. Deep scan opcional por gap

Existem configurações assimétricas:

```text
APPROVE2_EXTRA / APPROVE2_GAP
DENY3_EXTRA / DENY3_GAP
```

Elas permitem buscar mais clusters em casos específicos:

- `2/5` aprovado, para evitar falso negativo;
- `3/5` negado, para evitar falso positivo.

No melhor setup atual elas podem ficar em `0`, mas o código mantém suporte para religar caso o índice ou ambiente mude.

---

## Servidor HTTP com `io_uring`

O servidor está em `iouring_server.c`.

Operações:

```c
#define OP_ACCEPT 1
#define OP_READ   2
#define OP_WRITE  3
```

Loop principal:

```text
┌────────────────────────────┐
│ io_uring_wait_cqe          │
└──────────────┬─────────────┘
               │
               ▼
       handle_cqe(cqe)
               │
     ┌─────────┼─────────┐
     │         │         │
     ▼         ▼         ▼
  ACCEPT      READ      WRITE
     │         │         │
     ▼         ▼         ▼
 aloca      tenta      envia
 conn       processar  resposta
```

Cada conexão usa um slot fixo:

```c
#define MAX_CONNS 512
#define REQ_BUF_SIZE 2048
#define RES_BUF_SIZE 512
```

A estrutura guarda:

```c
fd
used
close_after_write
req_buf
req_len
res_ptr
res_len
res_sent
```

As respostas são ponteiros para buffers pré-montados, não cópias dinâmicas.

### CQE batch

```c
#define CQE_BATCH_LIMIT 1
```

O loop processa uma quantidade limitada de completions por rodada. Esse valor influencia pacing e p99:

```text
batch menor
  -> menos burst
  -> mais fairness com LB/API
  -> pode reduzir p99

batch maior
  -> mais throughput bruto
  -> pode aumentar fila e cauda
```

### UDS vs TCP

Por padrão:

```text
LISTEN_TCP=0
```

Então a API usa Unix Domain Socket:

```text
/sockets/api1.sock
/sockets/api2.sock
```

TCP também existe para debug:

```bash
LISTEN_TCP=1 PORT=9999 ./rinha_backend
```

---

## Respostas HTTP pré-montadas

`http_responses_init()` prepara respostas no startup.

```text
resp_score[0] -> approved true,  fraud_score 0.0000
resp_score[1] -> approved true,  fraud_score 0.2000
resp_score[2] -> approved true,  fraud_score 0.4000
resp_score[3] -> approved false, fraud_score 0.6000
resp_score[4] -> approved false, fraud_score 0.8000
resp_score[5] -> approved false, fraud_score 1.0000
```

O hot path só seleciona o ponteiro correto:

```c
set_response(c, resp_score[frauds], resp_score_len[frauds], 0);
```

---

## MCC risk

`mcc_risk.c` mantém uma tabela de 10.000 posições.

```text
mcc_risk_by_code[10000]
```

MCC desconhecido usa `0.50`. O arquivo `mcc_risk.json` pode sobrescrever valores.

Exemplo:

```json
{
  "5411": 0.15,
  "7995": 0.85,
  "5999": 0.50
}
```

---

## Variáveis de ambiente

### Arquivos

| Variável | Default | Descrição |
|---|---|---|
| `INDEX_PATH` | `resources/index.bin` | caminho do índice IVF6 |
| `MCC_RISK_PATH` | `resources/mcc_risk.json` | tabela de risco MCC |

### Busca IVF

| Variável | Default | Min | Max | Descrição |
|---|---:|---:|---:|---|
| `IVF_NPROBE` | `8` | `1` | `2048` | clusters escaneados na primeira fase |
| `IVF_RETRY_EXTRA` | `16` | `0` | `2048` | clusters extras quando resultado é `2/5` ou `3/5` |
| `RETRY_ON_BOUNDARY` | `1` | `0` | `1` | ativa retry em fronteira |
| `APPROVE2_EXTRA` | `0` | `0` | `2048` | extra para caso `2/5` ambíguo |
| `APPROVE2_GAP` | `0` | `0` | `UINT64_MAX` | gap máximo para acionar `APPROVE2_EXTRA` |
| `DENY3_EXTRA` | `0` | `0` | `2048` | extra para caso `3/5` ambíguo |
| `DENY3_GAP` | `0` | `0` | `UINT64_MAX` | gap máximo para acionar `DENY3_EXTRA` |

### Servidor/API

| Variável | Default | Descrição |
|---|---:|---|
| `WORKERS` | `1` | número de processos workers |
| `LISTEN_TCP` | `0` | `0` = UDS, `1` = TCP |
| `PORT` | `9999` | porta TCP |
| `HOST` | `0.0.0.0` | host TCP |
| `UDS_PATH` | `/tmp/rinha.sock` | caminho do Unix Domain Socket |
| `SOCKET_PATH` | `/tmp/rinha.sock` | alias usado se `UDS_PATH` não vier |
| `UDS_MODE` | `666` | permissão do socket UDS |
| `UNLINK_UDS` | `1` | remove socket antigo antes do bind |
| `TCP_NODELAY` | `1` | ativa TCP_NODELAY quando TCP está ligado |
| `SO_REUSEPORT_ENABLED` | `1` | tenta usar SO_REUSEPORT |

### `io_uring`

| Variável | Default | Min | Max | Descrição |
|---|---:|---:|---:|---|
| `IOURING_QD` | `1024` | `64` | `32768` | queue depth |
| `ACCEPT_SQES` | `64` | `1` | `4096` | accepts pendurados |
| `BACKLOG` | `4096` | `16` | `65535` | backlog do socket |
| `IOURING_SQPOLL` | `0` | `0` | `1` | tenta SQPOLL |
| `IOURING_SQPOLL_CPU` | `-1` | `-1` | `256` | CPU alvo para SQPOLL |

### Normalização

| Variável | Default | Descrição |
|---|---:|---|
| `AMOUNT_DIVISOR` | `10000.0` | normaliza valor da transação |
| `INSTALLMENTS_DIVISOR` | `12.0` | normaliza parcelas |
| `TX24H_DIVISOR` | `20.0` | normaliza transações em 24h |
| `KM_DIVISOR` | `1000.0` | normaliza distâncias |
| `MERCHANT_AMOUNT_DIVISOR` | `10000.0` | normaliza média do merchant |

### Build do índice

| Variável | Default | Descrição |
|---|---:|---|
| `IVF_TRAIN_SAMPLE` | `N` | tamanho da amostra de treino |
| `IVF_TRAIN_ITERS` | `60` | iterações de k-means |
| `IVF_FULL_REFINE_ITERS` | `3` | passagens completas finais |
| `IVF_RESTARTS` | `4` | restarts do treinamento |
| `IVF_SEED` | `42` | seed determinística |
| `IVF_KMEANSPP` | `1` | inicialização k-means++ |

---

## Build e execução

### Dependências

Em Debian/Ubuntu:

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build liburing-dev zlib1g-dev
```

### Compilar

Exemplo com CMake/Ninja:

```bash
cmake -S . -B cmake-build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build cmake-build-release -j"$(nproc)"
```

Para o Mac Mini Late 2014/Haswell, flags típicas são:

```text
-O3 -march=haswell -mtune=haswell -mavx2 -flto -fomit-frame-pointer -DNDEBUG
```

### Gerar índice

```bash
IVF_TRAIN_SAMPLE=3000000 \
IVF_TRAIN_ITERS=60 \
IVF_FULL_REFINE_ITERS=3 \
IVF_RESTARTS=4 \
IVF_SEED=42 \
IVF_KMEANSPP=1 \
./cmake-build-release/build_index resources/references.json.gz resources/index.bin
```

### Rodar API com UDS

```bash
INDEX_PATH=resources/index.bin \
MCC_RISK_PATH=resources/mcc_risk.json \
LISTEN_TCP=0 \
UDS_PATH=/tmp/rinha.sock \
UDS_MODE=666 \
UNLINK_UDS=1 \
IVF_NPROBE=8 \
IVF_RETRY_EXTRA=16 \
RETRY_ON_BOUNDARY=1 \
APPROVE2_EXTRA=0 \
DENY3_EXTRA=0 \
./cmake-build-release/rinha_backend
```

Teste:

```bash
curl --unix-socket /tmp/rinha.sock \
  -X POST http://localhost/fraud-score \
  -H 'Content-Type: application/json' \
  --data @transaction.json
```

Healthcheck:

```bash
curl --unix-socket /tmp/rinha.sock http://localhost/ready -i
```

---

## Tuning de performance

### API

Config base que tende a preservar latência baixa e 0 falsos com índice bem treinado:

```yaml
IVF_NPROBE: "8"
IVF_RETRY_EXTRA: "16"
RETRY_ON_BOUNDARY: "1"
APPROVE2_EXTRA: "0"
APPROVE2_GAP: "0"
DENY3_EXTRA: "0"
DENY3_GAP: "0"
WORKERS: "1"
IOURING_QD: "1024"
ACCEPT_SQES: "64"
BACKLOG: "4096"
IOURING_SQPOLL: "0"
```

### Load balancer

Para p99 baixo, o LB não deve criar bursts enormes. Uma configuração que costuma impor backpressure melhor:

```yaml
RING_ENTRIES: "16384"
ACCEPT_BATCH: "1"
MAX_CONNS: "32"
BUF_SIZE: "1024"
```

### Como interpretar knobs

```text
IVF_NPROBE maior
  -> mais recall
  -> mais scan base
  -> pode zerar falsos com p99 maior

IVF_RETRY_EXTRA maior
  -> mais segurança em 2/5 e 3/5
  -> só afeta fronteira
  -> pode entrar no p99 se fronteira for frequente

ACCEPT_BATCH menor no LB
  -> menos burst
  -> mais pacing
  -> pode baixar p99 sistêmico

MAX_CONNS menor no LB
  -> menos concorrência em voo
  -> menos fila
  -> risco de throughput se ficar baixo demais
```

### Medições úteis em Docker

CPU throttling:

```bash
for c in tornado rinha-api1 rinha-api2; do
  pid=$(docker inspect -f '{{.State.Pid}}' "$c")
  cg=$(awk -F: '$1=="0"{print $3}' /proc/$pid/cgroup)
  echo "==== $c ===="
  cat /sys/fs/cgroup"$cg"/cpu.stat 2>/dev/null || true
done
```

Memória:

```bash
for c in tornado rinha-api1 rinha-api2; do
  pid=$(docker inspect -f '{{.State.Pid}}' "$c")
  cg=$(awk -F: '$1=="0"{print $3}' /proc/$pid/cgroup)
  echo "==== $c ===="
  cat /sys/fs/cgroup"$cg"/memory.current 2>/dev/null || true
  cat /sys/fs/cgroup"$cg"/memory.events 2>/dev/null || true
done
```

Page faults:

```bash
for c in tornado rinha-api1 rinha-api2; do
  pid=$(docker inspect -f '{{.State.Pid}}' "$c")
  echo "==== $c ===="
  awk '{print "minor_faults=" $10, "major_faults=" $12}' /proc/$pid/stat
done
```

---

## Estrutura dos arquivos

```text
src/
├── build_index.c        # gera index.bin IVF6
├── common.h             # constantes, helpers, quantização, env helpers
├── config.c             # carrega variáveis de ambiente
├── config.h
├── dataset.c            # carrega IVF6 e converte para AoSoA16
├── dataset.h            # estrutura global do índice em memória
├── http_responses.c     # respostas HTTP pré-montadas
├── http_responses.h
├── iouring_server.c     # servidor HTTP com io_uring
├── iouring_server.h
├── ivf_search.c         # seleção de clusters, bbox, scan AoSoA16, top-k
├── ivf_search.h
├── main.c               # bootstrap, workers, startup
├── mcc_risk.c           # tabela de risco por MCC
├── mcc_risk.h
├── vectorizer.c         # JSON -> vetor de 14 dimensões
└── vectorizer.h
```

---

## Checklist antes de rodar

```text
[ ] references.json.gz está disponível para gerar o índice
[ ] index.bin foi gerado em formato IVF6
[ ] build_index.c usa IVF_K=2048
[ ] common.h usa IVF_CLUSTERS=2048
[ ] FIX_SCALE é 10000.0 no build e runtime
[ ] API encontra INDEX_PATH
[ ] MCC_RISK_PATH existe ou defaults são aceitáveis
[ ] UDS_PATH é diferente para api1/api2
[ ] LB aponta para os sockets corretos
[ ] binário foi compilado com AVX2 para Haswell
[ ] docker compose respeita 1 CPU / 350 MB total
[ ] não há logs por request no hot path
```

---

## TL;DR

```text
JSON de transação
  -> parser HTTP mínimo
  -> parser JSON especializado
  -> vetor float[14]
  -> quantização int16 scale=10000
  -> ranking de 2048 centróides IVF
  -> scan de clusters em layout AoSoA16
  -> bbox pruning
  -> top-5 por distância/orig_id
  -> conta labels fraud
  -> resposta HTTP pré-montada
```

A regra final é simples:

```text
fraud_score = frauds_no_top5 / 5
approved = frauds_no_top5 < 3
```

A complexidade do projeto está em fazer isso dentro do orçamento da Rinha: pouco CPU, pouca memória, duas APIs atrás de um LB e p99 mirando sub-milissegundo. Para isso o código combina build offline pesado, IVF6, `int16`, AoSoA16, AVX2, `io_uring`, UDS, respostas pré-montadas e controle cuidadoso de burst no balanceador.
