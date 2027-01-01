#pragma once
#include "simd.h"
#include "zobrist.h"
#include "search_stats.h"
#include <math.h>
#include <algorithm>
#include <array>
//taken from stormphrax 
#ifdef _MSC_VER
#define SP_MSVC
#pragma push_macro("_MSC_VER")
#undef _MSC_VER
#endif

#include "external/incbin.h"

#ifdef SP_MSVC
#pragma pop_macro("_MSC_VER")
#undef SP_MSVC
#endif

namespace evaluation{

inline const int mg_value[6] = {42, 184, 207, 261, 642, 10000};
inline const int eg_value[6] = {71, 242, 265, 538, 1067, 10000};

inline float cpToVal(int cp){
  //atanf differs in the last bit between platforms, which changes the bench. atan rounded to float does not
  const float angle = std::atan(double(cp/Aurora::cpMultiplier.value));
  return std::clamp(angle/1.57079633, -1.0, 1.0);
}

inline int valToCp(float val){
  return std::clamp(
            std::round(std::tan(std::min(std::max(double(val), -0.9999), 0.9999)*1.57079633)*Aurora::cpMultiplier.value)
        , -100000.0, 100000.0);
}

//A simple 768->N*2->1 NNUE
#ifndef NNUE_HIDDEN
#define NNUE_HIDDEN 256
#endif
const int NNUEhiddenNeurons = NNUE_HIDDEN;

#ifndef NNUE_INPUT_BUCKETS
#define NNUE_INPUT_BUCKETS 1
#endif
const int NNUEinputBuckets = NNUE_INPUT_BUCKETS;

#if NNUE_INPUT_BUCKETS == 16
//Board quadrant x quadrant of the king's own 4x4 corner.
inline const int inputBucketLayout[64] = {
     0,  0,  1,  1,   2,  2,  3,  3,
     0,  0,  1,  1,   2,  2,  3,  3,
     4,  4,  5,  5,   6,  6,  7,  7,
     4,  4,  5,  5,   6,  6,  7,  7,
     8,  8,  9,  9,  10, 10, 11, 11,
     8,  8,  9,  9,  10, 10, 11, 11,
    12, 12, 13, 13,  14, 14, 15, 15,
    12, 12, 13, 13,  14, 14, 15, 15,
};
#else
//queenside/kingside x own-half/far-half.
inline const int inputBucketLayout[64] = {
    0, 0, 0, 0,  1, 1, 1, 1,
    0, 0, 0, 0,  1, 1, 1, 1,
    0, 0, 0, 0,  1, 1, 1, 1,
    0, 0, 0, 0,  1, 1, 1, 1,
    2, 2, 2, 2,  3, 3, 3, 3,
    2, 2, 2, 2,  3, 3, 3, 3,
    2, 2, 2, 2,  3, 3, 3, 3,
    2, 2, 2, 2,  3, 3, 3, 3,
};
#endif

//perspective 0 = white, 1 = black. bulletformat stores the stm king absolute and the ntm king
//already flipped by ^56, matching how Chess768 orients each side's features, so black buckets
//on its king seen from black's side.
inline int inputBucketFor(chess::Board& board, int perspective){
  if(NNUEinputBuckets == 1){return 0;}
  uint8_t kingSquare = bitscanForward(board.getPieces(chess::Colors(perspective), chess::KING));
  return inputBucketLayout[perspective == 0 ? kingSquare : (kingSquare ^ 56)];
}

const int WeightsPerVec = sizeof(SIMD::Vec) / sizeof(int16_t);

inline const int switchPieceColor[13] = {0, 7, 8, 9, 10, 11, 12, 1, 2, 3, 4, 5, 6};

template<int numHiddenNeurons>
struct NNUEparameters{
    alignas(SIMD::Alignment) std::array<std::array<int16_t, numHiddenNeurons>, 768*NNUEinputBuckets> hiddenLayerWeights;
    alignas(SIMD::Alignment) std::array<int16_t, numHiddenNeurons> hiddenLayerBiases;
    alignas(SIMD::Alignment) std::array<int16_t, int(2*numHiddenNeurons)> outputLayerWeights;
    int16_t outputLayerBias;
};

extern "C" {
  INCBIN_EXTERN(networkData);
}

inline const NNUEparameters<NNUEhiddenNeurons>* const nnueParameters = reinterpret_cast<
                                                           const NNUEparameters<NNUEhiddenNeurons>*
                                                                           >(gnetworkDataData);

//Feature rows that a move adds and removes for each perspective, computed from the pre-move board
//so that the accumulator only has to be touched if the position is actually evaluated.
struct AccumulatorUpdate{
  int added[2][2];
  int removed[2][2];
  int numAdded = 0;
  int numRemoved = 0;
  //A king that lands in a different bucket moves every feature of its own perspective to another
  //weight block, so that perspective has to be rebuilt from the moved board. -1 if there is none.
  int refreshPerspective = -1;

  AccumulatorUpdate(chess::Board& board, chess::Move move){
    const uint8_t startSquare = move.getStartSquare();
    const uint8_t endSquare = move.getEndSquare();
    const chess::MoveFlags moveFlags = move.getMoveFlags();
    const bool isBlack = board.sideToMove == chess::BLACK;
    const int colorOffset = isBlack ? 6 : 0;
    const int movingPiece = board.mailbox[0][startSquare];
    const int bucketOffset[2] = {768*inputBucketFor(board, 0), 768*inputBucketFor(board, 1)};

    auto featureRow = [&](int perspective, int piece, uint8_t square){
      return perspective == 0
        ? bucketOffset[0]+64*(piece-1)+square
        : bucketOffset[1]+64*(switchPieceColor[piece]-1)+(square^56);
    };
    auto add = [&](int piece, uint8_t square){
      for(int p=0; p<2; p++){added[p][numAdded] = featureRow(p, piece, square);}
      numAdded++;
    };
    auto remove = [&](int piece, uint8_t square){
      for(int p=0; p<2; p++){removed[p][numRemoved] = featureRow(p, piece, square);}
      numRemoved++;
    };

    remove(movingPiece, startSquare);
    add(moveFlags == chess::PROMOTION ? move.getPromotionPiece()+colorOffset : movingPiece, endSquare);

    if(moveFlags == chess::ENPASSANT){
      const uint8_t theirPawnSquare = isBlack ? endSquare+8 : endSquare-8;
      remove(board.mailbox[0][theirPawnSquare], theirPawnSquare);
    }
    else if(moveFlags == chess::CASTLE){
      const uint8_t firstRankSquare = isBlack ? 56 : 0;
      const bool isQueenside = squareIndexToFile(endSquare) == 2;
      remove(chess::ROOK+colorOffset, firstRankSquare+(isQueenside ? 0 : 7));
      add(chess::ROOK+colorOffset, firstRankSquare+(isQueenside ? 3 : 5));
    }
    else if(board.mailbox[0][endSquare] != 0){
      remove(board.mailbox[0][endSquare], endSquare);
    }

    if(NNUEinputBuckets > 1 && movingPiece == chess::KING+colorOffset){
      const uint8_t flip = isBlack ? 56 : 0;
      if(inputBucketLayout[startSquare^flip] != inputBucketLayout[endSquare^flip]){refreshPerspective = isBlack ? 1 : 0;}
    }
  }
};

template<int numHiddenNeurons>
struct NNUE{
  using Accumulator = std::array<std::array<int16_t, numHiddenNeurons>, 2>;

  alignas(SIMD::Alignment) Accumulator accumulator = {{{{0}}}};
  const NNUEparameters<numHiddenNeurons>* parameters;

  NNUE(const NNUEparameters<numHiddenNeurons>* parameters) : parameters(parameters) {}

  int evaluate(chess::Colors sideToMove){
    //Adapted from Obsidian https://github.com/gab8192/Obsidian/blob/main/Obsidian/nnue.cpp
    SIMD::Vec stmAcc;
    SIMD::Vec oppAcc;

    const SIMD::Vec vecZero = SIMD::vecSetZero();
    const SIMD::Vec vecQA = SIMD::vecSet1Epi16(255);

    SIMD::Vec sum = SIMD::vecSetZero();
    SIMD::Vec v0; SIMD::Vec v1;

    for (int i = 0; i < numHiddenNeurons / WeightsPerVec; ++i) {
      // Side to move
      stmAcc = SIMD::load(reinterpret_cast<const SIMD::Vec *>(&accumulator[sideToMove][i * WeightsPerVec]));
      v0 = SIMD::maxEpi16(stmAcc, vecZero); // clip
      v0 = SIMD::minEpi16(v0, vecQA); // clip
      v1 = SIMD::mulloEpi16(v0, SIMD::load( // multiply with output layer weights
        reinterpret_cast<const SIMD::Vec *>(&parameters->outputLayerWeights[i * WeightsPerVec])));
      v1 = SIMD::maddEpi16(v0, v1); // square
      sum = SIMD::addEpi32(sum, v1); // collect the result

      // Non side to move
      oppAcc = SIMD::load(reinterpret_cast<const SIMD::Vec *>(&accumulator[!sideToMove][i * WeightsPerVec]));
      v0 = SIMD::maxEpi16(oppAcc, vecZero);
      v0 = SIMD::minEpi16(v0, vecQA);
      v1 = SIMD::mulloEpi16(v0,SIMD::load(
        reinterpret_cast<const SIMD::Vec *>(&parameters->outputLayerWeights[numHiddenNeurons + i * WeightsPerVec])));
      v1 = SIMD::maddEpi16(v0, v1);
      sum = SIMD::addEpi32(sum, v1);
    }
    int unsquared = SIMD::vecHaddEpi32(sum) / 255 + parameters->outputLayerBias;

    return (unsquared * 400) / (255 * 64) + 13;
  }

  void refreshPerspective(chess::Board& board, int perspective){
    const int bucketOffset = 768*inputBucketFor(board, perspective);
    auto& acc = accumulator[perspective];
    acc = parameters->hiddenLayerBiases;

    for(int square=0; square<64; square++){
      const uint8_t piece = board.mailbox[perspective][square];
      if(piece != 0){
        const auto& weights = parameters->hiddenLayerWeights[bucketOffset+64*(piece-1)+square];
        for(int i=0; i<numHiddenNeurons; i++){acc[i] += weights[i];}
      }
    }
  }

  void refreshAccumulator(chess::Board& board){
    refreshPerspective(board, 0);
    refreshPerspective(board, 1);
  }

  //Writes the accumulator for `movedBoard`, given the parent position's accumulator and the update
  //computed from the parent position. `parent` must not alias this object's accumulator.
  void applyUpdate(const Accumulator& parent, const AccumulatorUpdate& update, chess::Board& movedBoard){
    for(int perspective=0; perspective<2; perspective++){
      if(perspective == update.refreshPerspective){
        refreshPerspective(movedBoard, perspective);
        continue;
      }
      const auto& weights = parameters->hiddenLayerWeights;
      const int16_t* const from = parent[perspective].data();
      int16_t* const __restrict to = accumulator[perspective].data();
      const int16_t* const add0 = weights[update.added[perspective][0]].data();
      const int16_t* const sub0 = weights[update.removed[perspective][0]].data();

      if(update.numRemoved == 1){
        for(int i=0; i<numHiddenNeurons; i++){to[i] = from[i] + add0[i] - sub0[i];}
        continue;
      }
      const int16_t* const sub1 = weights[update.removed[perspective][1]].data();
      if(update.numAdded == 1){
        for(int i=0; i<numHiddenNeurons; i++){to[i] = from[i] + add0[i] - sub0[i] - sub1[i];}
        continue;
      }
      const int16_t* const add1 = weights[update.added[perspective][1]].data();
      for(int i=0; i<numHiddenNeurons; i++){to[i] = from[i] + add0[i] + add1[i] - sub0[i] - sub1[i];}
    }
  }

  void updateAccumulator(chess::Board& board, chess::Move move){
    const Accumulator parent = accumulator;
    const AccumulatorUpdate update(board, move);
    chess::makeMove(board, move);
    applyUpdate(parent, update, board);
  }
};

inline void init(){
  lookupTables::init();
}

inline const int gamephaseInc[6] = {0, 1, 1, 2, 4, 0};

inline const int gamePhase = 24;

//Static Exchange Evaluation
//Returns the value in cp from the current board's sideToMove's perspective on how good 
//capturing an enemy piece on targetSquare is
//Returns 0 if the capture is not good for the current board's sideToMove or if there is no capture
//Threshold is the highest SEE value we have already found (see the part in evaluate() which runs SEE())
inline int SEE(chess::Board& board, uint8_t targetSquare, int threshold = 0, int piecePos = 64){
  int values[32];
  int i=0;

  chess::Pieces currPiece = board.findPiece(targetSquare); //The original target piece;
                                                           //piece of the opponent of the current sideToMove
  if(currPiece == chess::null){currPiece = chess::PAWN;} //the move is en passant
  
  values[i] = (mg_value[currPiece-1] * gamePhase + eg_value[currPiece-1] * (24-gamePhase));

  chess::Colors us = board.sideToMove;
  U64 white = board.white;
  U64 black = board.black;

  board.sideToMove = chess::Colors(!board.sideToMove);
  bool isOurSideToMove = false;

  if(piecePos == 64){
    piecePos = board.squareUnderAttack(targetSquare);
  }
  //See https://www.chessprogramming.org/Alpha-Beta#Negamax_Framework for the
  //recursive implementation this implementation is based on
  int alpha = -999999;
  int beta = -(threshold*24);

  while(piecePos<=63){
    i++;

    //Alpha Beta pruning does not affect the result of the SEE
    if(-values[i-1] >= beta){break;}
    if(-values[i-1] > alpha){alpha = -values[i-1];}
    int placeholder = alpha; alpha = -beta; beta = -placeholder;

    chess::Pieces leastValuableAttacker = board.findPiece(piecePos);
    //The value for the enemy of the side of the leastValuableAttacker if the leastValuableAttacker is captured
    values[i] = (mg_value[leastValuableAttacker-1] * gamePhase + 
                 eg_value[leastValuableAttacker-1] * (24-gamePhase)) -
                values[i-1];

    board.sideToMove = chess::Colors(!board.sideToMove); isOurSideToMove = !isOurSideToMove;
    board.unsetColors(1ULL << piecePos, chess::Colors(isOurSideToMove ? us : !us));

    piecePos = board.squareUnderAttack(targetSquare);
  }

  board.sideToMove = us;
  board.white = white;
  board.black = black;

  return (isOurSideToMove ? beta : -beta)/24;
}

inline const std::array<uint8_t, 13> sidedPieceToPiece = {0, 1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 6};

inline int mvvLva(chess::Board& board, chess::Move move){
  const chess::MoveFlags flags = move.getMoveFlags();
  const uint8_t victim = flags == chess::ENPASSANT ? 1 : board.mailbox[0][move.getEndSquare()];
  int gain = victim == 0 ? 0 : mg_value[sidedPieceToPiece[victim]-1];
  if(flags == chess::PROMOTION){gain += mg_value[move.getPromotionPiece()-1] - mg_value[chess::PAWN-1];}
  return 30*gain - mg_value[sidedPieceToPiece[board.mailbox[0][move.getStartSquare()]]-1];
}

inline int captureGain(chess::Board& board, chess::Move move){
  const chess::MoveFlags flags = move.getMoveFlags();

  int gain = 0;
  if(flags == chess::ENPASSANT){
    gain = mg_value[chess::PAWN-1];
  }
  else{
    const uint8_t victim = board.mailbox[0][move.getEndSquare()];
    if(victim != 0){gain = mg_value[sidedPieceToPiece[victim]-1];}
  }

  if(flags == chess::PROMOTION){
    gain += mg_value[move.getPromotionPiece()-1] - mg_value[chess::PAWN-1];
  }

  return gain;
}

//Attacks of whole sets of sliders at once: a flood fill with one lane per axis (file, rank, two diagonals).
struct RayFill{
  using Lanes = U64 __attribute__((vector_size(32)));
  static constexpr Lanes one{8, 1, 9, 7}, two{16, 2, 18, 14}, four{32, 4, 36, 28};
  static constexpr Lanes upMask{~0ULL, ~bitboards::fileA, ~bitboards::fileA, ~bitboards::fileH}, downMask{~0ULL, ~bitboards::fileH, ~bitboards::fileH, ~bitboards::fileA};
  struct Attacks{U64 line, diag;};
  Lanes up1, up2, up4, down1, down2, down4;

  RayFill(U64 empty){
    const Lanes e{empty, empty, empty, empty};
    up1 = e & upMask; up2 = up1 & (up1 << one); up4 = up2 & (up2 << two);
    down1 = e & downMask; down2 = down1 & (down1 >> one); down4 = down2 & (down2 >> two);
  }
  Attacks attacks(U64 lineSliders, U64 diagSliders) const{
    Lanes up{lineSliders, lineSliders, diagSliders, diagSliders}, down = up;
    up |= up1 & (up << one); up |= up2 & (up << two); up |= up4 & (up << four);
    down |= down1 & (down >> one); down |= down2 & (down >> two); down |= down4 & (down >> four);
    const Lanes all = ((up << one) & upMask) | ((down >> one) & downMask);
    return {all[0] | all[1], all[2] | all[3]};
  }
};

inline U64 pieceAttacks(chess::Pieces type, uint8_t sq, U64 occ){
  using namespace lookupTables;
  return type == chess::KNIGHT ? knightTable[sq] : type == chess::BISHOP ? getBishopAttacks(sq, occ) : type == chess::ROOK ? getRookAttacks(sq, occ) : getBishopAttacks(sq, occ) | getRookAttacks(sq, occ);
}
inline U64 knightSetAttacks(U64 n){
  using namespace bitboards;
  const U64 one = ((n << 1) & ~fileA) | ((n >> 1) & ~fileH), two = ((n << 2) & ~(fileA | fileB)) | ((n >> 2) & ~(fileG | fileH));
  return (one << 16) | (one >> 16) | (two << 8) | (two >> 8);
}
inline U64 pawnSetAttacks(U64 p, chess::Colors color){
  using namespace bitboards;
  return color == chess::WHITE ? ((p << 7) & ~fileH) | ((p << 9) & ~fileA) : ((p >> 7) & ~fileA) | ((p >> 9) & ~fileH);
}

//Does moving our piece from -> to, a quiet direct check that is not a double pawn push, mate? Same answer as making the
//move and generating replies, without copying the board.
inline bool isQuietCheckMate(chess::Board& board, chess::Pieces type, uint8_t from, uint8_t to){
  using namespace lookupTables;
  const U64 toBb = 1ULL << to, change = toBb | (1ULL << from), theirs = board.getTheirPieces(), king = theirs & board.kings;
  const U64 occ = board.occupied ^ change, ours = board.getOurPieces() ^ change, others = ours & ~toBb;
  auto placed = [&](U64 set, bool isMover)->U64{return (others & set) | (isMover ? toBb : 0);};
  const U64 diag = placed(board.bishops | board.queens, type == chess::BISHOP || type == chess::QUEEN), line = placed(board.rooks | board.queens, type == chess::ROOK || type == chess::QUEEN);
  const U64 knights = placed(board.knights, type == chess::KNIGHT), pawns = placed(board.pawns, type == chess::PAWN);
  const U64 theirDiag = theirs & (board.bishops | board.queens), theirLine = theirs & (board.rooks | board.queens), theirKnights = theirs & board.knights, theirPawns = theirs & board.pawns;
  const uint8_t ksq = bitscanForward(king), ourKsq = bitscanForward(ours & board.kings);
  const U64 kingDiag = getBishopAttacks(ksq, occ), kingLine = getRookAttacks(ksq, occ);

  //Capture or block, unless a discovered second check leaves only king moves
  if(!(((kingDiag & diag) | (kingLine & line)) & others)){
    const bool slider = type != chess::KNIGHT && type != chess::PAWN;
    const U64 between = !slider ? 0 : kingLine & toBb ? kingLine & getRookAttacks(to, occ) : kingDiag & getBishopAttacks(to, occ);
    U64 defenders = pawnAttackTable[board.sideToMove][to] & theirPawns;
    for(U64 target = toBb | between; target;){
      const uint8_t sq = popLsb(target);
      defenders |= (knightTable[sq] & theirKnights) | (getBishopAttacks(sq, occ) & theirDiag) | (getRookAttacks(sq, occ) & theirLine);
    }
    const bool white = board.sideToMove == chess::WHITE;
    const U64 onePush = white ? between << 8 : between >> 8, viaEmpty = onePush & ~occ;
    defenders |= theirPawns & (onePush | (white ? (viaEmpty & bitboards::rank6) << 8 : (viaEmpty & bitboards::rank3) >> 8));
    if(defenders){
      U64 pinned = 0;
      for(U64 p = getBishopAttacks(ksq, occ ^ (kingDiag & theirs)) & diag & ~kingDiag; p;){pinned |= getBishopAttacks(popLsb(p), occ) & kingDiag & theirs;}
      for(U64 p = getRookAttacks(ksq, occ ^ (kingLine & theirs)) & line & ~kingLine; p;){pinned |= getRookAttacks(popLsb(p), occ) & kingLine & theirs;}
      if(defenders & ~pinned){return false;}
    }
  }

  for(U64 step = kingTable[ksq] & ~theirs & ~kingTable[ourKsq] & ~pawnSetAttacks(pawns, board.sideToMove); step;){
    const uint8_t sq = popLsb(step);
    if(!((knightTable[sq] & knights) | (getBishopAttacks(sq, occ ^ king) & diag) | (getRookAttacks(sq, occ ^ king) & line))){return false;}
  }
  //Our own king must not be left in check
  return !((getBishopAttacks(ourKsq, occ) & theirDiag) | (getRookAttacks(ourKsq, occ) & theirLine) | (knightTable[ourKsq] & theirKnights) | (pawnAttackTable[board.sideToMove][ourKsq] & theirPawns));
}

//Is there a quiet, direct check by a piece or pawn that mates at once? Discovered checks are not tried.
inline bool quietMateInOne(chess::Board& board){
  using namespace lookupTables;
  const U64 ours = board.getOurPieces(), theirs = board.getTheirPieces(), king = theirs & board.kings, occ = board.occupied, empty = ~occ, pawns = ours & board.pawns;
  const uint8_t ksq = bitscanForward(king);
  const bool white = board.sideToMove == chess::WHITE;
  const U64 pieces[4] = {ours & board.knights, ours & board.bishops, ours & board.rooks, ours & board.queens};

  //We are to move, so none of our pieces attacks their king and these rays already run as if it were not there
  const RayFill fill(empty);
  const RayFill::Attacks minor = fill.attacks(pieces[2], pieces[1]), queen = fill.attacks(pieces[3], pieces[3]), check = fill.attacks(king, king);
  const U64 knightTo = knightSetAttacks(pieces[0]), queenTo = queen.line | queen.diag;
  U64 checks[4] = {knightTo & knightTable[ksq] & empty, minor.diag & check.diag & empty, minor.line & check.line & empty, queenTo & (check.line | check.diag) & empty};
  const U64 onePush = (white ? pawns << 8 : pawns >> 8) & empty, twoPush = (white ? (onePush & bitboards::rank3) << 8 : (onePush & bitboards::rank6) >> 8) & empty;
  U64 pawnChecks = (onePush | twoPush) & pawnAttackTable[!board.sideToMove][ksq] & ~(bitboards::rank1 | bitboards::rank8);
  const U64 escapes = kingTable[ksq] & ~theirs & ~(knightTo | minor.line | minor.diag | queenTo | pawnSetAttacks(pawns, board.sideToMove) | kingTable[bitscanForward(ours & board.kings)]);
  //A queen covers at most five king moves, other pieces fewer
  if(!(checks[0] | checks[1] | checks[2] | checks[3] | pawnChecks) | (popCount(escapes) > 5)){return false;}

  //The checking square must see every escape, at least on an empty board
  for(U64 e = escapes; e;){
    const uint8_t sq = popLsb(e);
    const U64 diag = rays::rays[4][sq] | rays::rays[5][sq] | rays::rays[6][sq] | rays::rays[7][sq], line = rays::rays[0][sq] | rays::rays[1][sq] | rays::rays[2][sq] | rays::rays[3][sq];
    checks[0] &= knightTable[sq]; checks[1] &= diag; checks[2] &= line; checks[3] &= diag | line; pawnChecks = 0;
  }
  for(int t=0; t<4; t++) for(U64 to = checks[t]; to;){
    const chess::Pieces type = chess::Pieces(chess::KNIGHT+t); const uint8_t sq = popLsb(to);
    for(U64 movers = pieceAttacks(type, sq, occ) & pieces[t]; movers;){
      const uint8_t from = popLsb(movers);
      if(escapes & ~pieceAttacks(type, sq, occ ^ king ^ (1ULL << from))){continue;}
      if(isQuietCheckMate(board, type, from, sq)){return true;}
    }
  }
  while(pawnChecks){
    const int to = popLsb(pawnChecks), from = to + (white ? -8 : 8);
    if(pawns & (1ULL << from)){if(isQuietCheckMate(board, chess::PAWN, from, to)){return true;} continue;}
    //A double push can be taken en passant, so let the move generator decide
    chess::Board next = board; chess::makeMove(next, chess::Move(from + (white ? -8 : 8), to));
    if(chess::isLegalMoves(next)){continue;}
    next.sideToMove = board.sideToMove;
    if(next.squareUnderAttack(bitscanForward(ours & board.kings)) > 63){return true;}
  }
  return false;
}

template<int numHiddenNeurons>
int qSearch(chess::Board& board, NNUE<numHiddenNeurons>& nnue, int alpha, int beta, int ply = 0){
  SEARCH_STAT(qsearchNodes);
  SEARCH_STAT_MAX(qsearchMaxPly, uint64_t(ply));

  const bool inCheck = ply < Aurora::qSearchEvasionPlies.value &&
                       board.squareUnderAttack(bitscanForward(board.getOurPieces(chess::KING))) <= 63;

  int eval;
  int bestEval;
  int standPat = 0;

  if(inCheck){
    const int qSearchMateScore = -100000;
    bestEval = qSearchMateScore;
  }
  else{
    eval = nnue.evaluate(board.sideToMove);
    bestEval = eval;

    if(eval >= beta){
      SEARCH_STAT(qsearchBetaCut);
      return eval;
    }

    standPat = eval;

    if(eval > alpha){alpha = eval;}

    if(ply < Aurora::qSearchMatePlies.value && quietMateInOne(board)){
      SEARCH_STAT(qsearchQuietMate);
      return 100000;
    }
  }

  chess::MoveList moves(board, !inCheck);

  std::array<int, 256> orderValue; // NOLINT(cppcoreguidelines-pro-type-member-init)
  int i=0;
  for(auto move : moves){orderValue[i] = mvvLva(board, move); i++;}

  typename NNUE<numHiddenNeurons>::Accumulator currAccumulator; // NOLINT(cppcoreguidelines-pro-type-member-init)
  bool isAccumulatorSaved = false;

  for(uint32_t i=0; i<moves.size(); i++){
    for(uint32_t j=i+1; j<moves.size(); j++) {
      if(orderValue[j] > orderValue[i]) {
          std::swap(orderValue[j], orderValue[i]);
          std::swap(moves.moveList[j], moves.moveList[i]);
      }
    }
    if(!inCheck && standPat + captureGain(board, moves[i]) + Aurora::deltaMargin.value <= alpha){
      SEARCH_STAT(qsearchDeltaPrune);
      continue;
    }

    const bool quietPromotion = moves[i].getMoveFlags() == chess::PROMOTION && board.mailbox[0][moves[i].getEndSquare()] == 0;
    if(!inCheck && !quietPromotion && SEE(board, moves[i].getEndSquare(), -1, moves[i].getStartSquare()) == -1){
      SEARCH_STAT(qsearchSeePrune);
      continue;
    }

    if(!isAccumulatorSaved){
      currAccumulator = nnue.accumulator;
      isAccumulatorSaved = true;
    }
    const AccumulatorUpdate update(board, moves[i]);
    chess::Board movedBoard = board;
    chess::makeMove(movedBoard, moves[i]);
    nnue.applyUpdate(currAccumulator, update, movedBoard);

    eval = -qSearch(movedBoard, nnue, -beta, -alpha, ply+1);
    
    if(eval > bestEval) bestEval = eval;
    if(eval > alpha) alpha = eval;
    if(eval >= beta){
      SEARCH_STAT(qsearchBetaCut);
      break;
    }
  }

  return bestEval;
}

template<int numHiddenNeurons>
int evaluate(chess::Board& board, NNUE<numHiddenNeurons>& nnue){
  int cpEvaluation = qSearch(board, nnue, -999999, 999999);

  return cpEvaluation;
}
}