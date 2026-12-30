#pragma once

#include "evaluation.h"
#include <array>
#include <cmath>
#include <vector>

namespace search::binary {

constexpr int learnVisits = 16;
constexpr int capacity = 4096;
constexpr int tables = 16;
constexpr int keyBits = 10;
constexpr int width = 1024;

struct Threshold {
  uint16_t neuron;
  uint8_t cutoff;
};

// Frozen for alcaeus-2. Seed 1729 samples 160 of the 320 most variable
// median comparisons within 40 calibration searches, side to move first.
inline constexpr Threshold tests[tables][keyBits] = {
  {{402, 0}, {1697, 17}, {1620, 0}, {2016, 0}, {234, 0}, {635, 31}, {1651, 0}, {1997, 63}, {1810, 0}, {1442, 134}},
  {{564, 0}, {765, 75}, {424, 0}, {1998, 13}, {2007, 0}, {1980, 0}, {392, 0}, {986, 0}, {1886, 113}, {0, 0}},
  {{862, 111}, {1603, 0}, {1434, 84}, {974, 11}, {1421, 0}, {1448, 0}, {1257, 100}, {520, 0}, {2013, 0}, {1580, 0}},
  {{1729, 0}, {1530, 0}, {325, 109}, {1525, 0}, {654, 0}, {677, 0}, {1738, 0}, {251, 0}, {1770, 0}, {596, 0}},
  {{1248, 0}, {1272, 0}, {774, 0}, {1278, 0}, {1893, 0}, {638, 12}, {644, 0}, {360, 0}, {1751, 0}, {790, 0}},
  {{546, 206}, {1188, 0}, {1568, 191}, {1570, 206}, {1826, 38}, {1258, 0}, {1486, 0}, {556, 0}, {530, 1}, {547, 139}},
  {{254, 0}, {1079, 0}, {1875, 10}, {1142, 0}, {98, 0}, {1426, 0}, {1752, 0}, {1662, 17}, {1148, 0}, {549, 0}},
  {{1355, 25}, {956, 0}, {1937, 0}, {724, 60}, {1701, 0}, {227, 0}, {972, 0}, {1619, 0}, {1216, 0}, {1334, 0}},
  {{706, 0}, {272, 0}, {815, 0}, {659, 0}, {1717, 0}, {310, 0}, {1061, 0}, {1598, 0}, {1326, 0}, {2010, 0}},
  {{1037, 5}, {1571, 132}, {147, 0}, {1416, 0}, {1592, 0}, {807, 0}, {989, 0}, {827, 37}, {1058, 0}, {1919, 0}},
  {{322, 0}, {276, 22}, {34, 0}, {1089, 0}, {854, 0}, {1713, 0}, {869, 0}, {1369, 0}, {1103, 4}, {370, 0}},
  {{898, 0}, {1480, 0}, {1602, 22}, {1243, 0}, {518, 31}, {1462, 0}, {714, 0}, {67, 81}, {389, 0}, {980, 92}},
  {{2046, 1}, {219, 0}, {776, 0}, {173, 0}, {1202, 0}, {1748, 56}, {1947, 0}, {39, 0}, {1816, 0}, {1878, 0}},
  {{55, 0}, {1275, 0}, {544, 186}, {782, 0}, {1528, 0}, {983, 0}, {461, 13}, {1485, 18}, {1806, 0}, {693, 0}},
  {{1446, 39}, {922, 0}, {1668, 0}, {689, 0}, {1300, 8}, {592, 0}, {248, 0}, {1741, 0}, {1467, 0}, {231, 0}},
  {{535, 25}, {1588, 0}, {802, 34}, {1880, 0}, {1707, 123}, {118, 0}, {1171, 0}, {940, 81}, {578, 25}, {1839, 0}},
};

using Signature = std::array<uint64_t, 32>;
struct Features {
  Signature bits;
  std::array<uint16_t, tables> keys;
};

inline Features describe(const evaluation::NNUE<width>& nnue, int side){
  Features result{};
  const int16_t* halves[] = {nnue.accumulator[side].data(), nnue.accumulator[!side].data()};
  for(int t = 0; t < tables; ++t){
    for(int bit = 0; bit < keyBits; ++bit){
      auto [index, cutoff] = tests[t][bit];
      result.keys[t] |= (halves[index / width][index % width] > cutoff) << bit;
    }
  }
  for(int i = 0; i < 2 * width; i += 64){
    const auto* values = halves[i / width] + i % width;
#if defined(__AVX2__)
    auto mask = [](const int16_t* p){
      auto a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
      auto b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 16));
      auto bytes = _mm256_packs_epi16(a, b);
      bytes = _mm256_permute4x64_epi64(bytes, 0xd8);
      return uint32_t(_mm256_movemask_epi8(_mm256_cmpgt_epi8(bytes, _mm256_setzero_si256())));
    };
    result.bits[i / 64] = mask(values) | (uint64_t(mask(values + 32)) << 32);
#else
    for(int j = 0; j < 64; ++j){
      result.bits[i / 64] |= uint64_t(values[j] > 0) << j;
    }
#endif
  }
  return result;
}

inline const auto weights = []{
  std::array<float, 2049> values{};
  for(size_t i = 0; i < values.size(); ++i){
    values[i] = std::exp2(-float(i) / 12);
  }
  return values;
}();

struct History {
  struct Record {
    Signature bits;
    float error;
    uint64_t hash;
  };
  using Bucket = std::array<uint32_t, 2>;
  std::vector<Bucket> buckets = std::vector<Bucket>(tables << keyBits);
  std::vector<Record> records = std::vector<Record>(capacity);
  uint32_t inserted = 0;
  uint64_t queries = 0, matches = 0;

  void clear(){
    std::fill(buckets.begin(), buckets.end(), Bucket{});
    inserted = queries = matches = 0;
  }

  void learn(const Features& position, uint64_t hash, float error){
    if(inserted == UINT32_MAX) clear();
    uint32_t id = ++inserted;
    records[id % capacity] = {position.bits, error, hash};
    for(int t = 0; t < tables; ++t){
      auto& bucket = buckets[(t << keyBits) + position.keys[t]];
      bucket = {id, bucket[0]};
    }
  }

  float predict(const Features& position, uint64_t hash){
    ++queries;
    uint32_t seen[tables * 2];
    int count = 0;
    float total = 0, mass = 1.f / 16;
    for(int t = 0; t < tables; ++t){
      for(uint32_t id : buckets[(t << keyBits) + position.keys[t]]){
        if(!id || inserted - id >= capacity) continue;
        if(std::find(seen, seen + count, id) != seen + count) continue;
        seen[count++] = id;
        const auto& record = records[id % capacity];
        if(record.hash == hash) continue;
        int distance = 0;
        for(size_t k = 0; k < position.bits.size(); ++k){
          distance += __builtin_popcountll(record.bits[k] ^ position.bits[k]);
        }
        float weight = weights[distance];
        total += weight * record.error;
        mass += weight;
        ++matches;
      }
    }
    return total / mass;
  }
};


template<int hidden>
inline void learnPosition(History& history, chess::Board& board, evaluation::NNUE<hidden>& nnue,
                          float searched, uint64_t hash){
  if constexpr(hidden == width){
    nnue.refreshAccumulator(board);
    auto position = describe(nnue, board.sideToMove);
    float raw = evaluation::cpToVal(evaluation::evaluate(board, nnue));
    if(std::abs(raw) < .99f) history.learn(position, hash, searched - raw);
  }
}

}
