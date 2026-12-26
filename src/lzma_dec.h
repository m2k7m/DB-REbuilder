/*
** Minimal freestanding LZMA ("lzma_alone" / .lzma) decoder.
**
** Written for the DB-REbuilder bootstrap loader: no libc, no globals, no
** heap.  The caller supplies the output buffer (which doubles as the
** dictionary, so the whole stream is decoded in one go) and a scratch area
** for the probability model (LZMA_PROBS_BYTES bytes).
**
** Follows the reference decoder described in the LZMA SDK (LzmaSpec.cpp,
** public domain, Igor Pavlov).
*/

#ifndef _LZMA_DEC_H_
#define _LZMA_DEC_H_

typedef unsigned short lzma_prob;

#define LZMA_HEADER_SIZE 13
#define LZMA_MAX_LCLP    4 /* xz uses lc=3 lp=0 by default */

/* Probability model layout (offsets in lzma_prob units). */
#define LZ_STATES      12
#define LZ_POS_MAX     16
#define LZ_IS_MATCH    0
#define LZ_IS_REP      (LZ_IS_MATCH + (LZ_STATES << 4))
#define LZ_IS_REP_G0   (LZ_IS_REP + LZ_STATES)
#define LZ_IS_REP_G1   (LZ_IS_REP_G0 + LZ_STATES)
#define LZ_IS_REP_G2   (LZ_IS_REP_G1 + LZ_STATES)
#define LZ_IS_REP0_LONG (LZ_IS_REP_G2 + LZ_STATES)
#define LZ_POS_SLOT    (LZ_IS_REP0_LONG + (LZ_STATES << 4))
#define LZ_SPEC_POS    (LZ_POS_SLOT + (4 << 6))
#define LZ_ALIGN       (LZ_SPEC_POS + 128 - 14)
#define LZ_LEN_SIZE    (2 + LZ_POS_MAX * 8 * 2 + 256)
#define LZ_LEN         (LZ_ALIGN + 16)
#define LZ_REP_LEN     (LZ_LEN + LZ_LEN_SIZE)
#define LZ_LITERAL     (LZ_REP_LEN + LZ_LEN_SIZE)
#define LZ_NUM_PROBS(lclp) (LZ_LITERAL + (0x300u << (lclp)))

#define LZMA_PROBS_BYTES (LZ_NUM_PROBS(LZMA_MAX_LCLP) * sizeof(lzma_prob))

typedef struct {
  const unsigned char *in;
  const unsigned char *in_end;
  unsigned int range;
  unsigned int code;
} lzma_rc;

static inline unsigned char
lzma_rc_byte(lzma_rc *rc) {
  return rc->in < rc->in_end ? *rc->in++ : 0;
}

static inline void
lzma_rc_norm(lzma_rc *rc) {
  if (rc->range < (1u << 24)) {
    rc->range <<= 8;
    rc->code = (rc->code << 8) | lzma_rc_byte(rc);
  }
}

static inline unsigned int
lzma_bit(lzma_rc *rc, lzma_prob *p) {
  unsigned int bound = (rc->range >> 11) * *p;
  unsigned int bit;

  if (rc->code < bound) {
    rc->range = bound;
    *p += ((1u << 11) - *p) >> 5;
    bit = 0;
  } else {
    rc->range -= bound;
    rc->code -= bound;
    *p -= *p >> 5;
    bit = 1;
  }
  lzma_rc_norm(rc);
  return bit;
}

static inline unsigned int
lzma_direct(lzma_rc *rc, unsigned int n) {
  unsigned int res = 0;

  do {
    rc->range >>= 1;
    rc->code -= rc->range;
    unsigned int t = 0u - (rc->code >> 31);
    rc->code += rc->range & t;
    lzma_rc_norm(rc);
    res = (res << 1) + (t + 1);
  } while (--n);

  return res;
}

static inline unsigned int
lzma_tree(lzma_rc *rc, lzma_prob *probs, unsigned int nbits) {
  unsigned int m = 1;

  for (unsigned int i = 0; i < nbits; i++) {
    m = (m << 1) + lzma_bit(rc, &probs[m]);
  }
  return m - (1u << nbits);
}

static inline unsigned int
lzma_tree_rev(lzma_rc *rc, lzma_prob *probs, unsigned int nbits) {
  unsigned int m = 1;
  unsigned int sym = 0;

  for (unsigned int i = 0; i < nbits; i++) {
    unsigned int bit = lzma_bit(rc, &probs[m]);
    m = (m << 1) + bit;
    sym |= bit << i;
  }
  return sym;
}

static inline unsigned int
lzma_len(lzma_rc *rc, lzma_prob *lp, unsigned int pos_state) {
  /* layout: choice, choice2, low[16][8], mid[16][8], high[256] */
  if (!lzma_bit(rc, &lp[0])) {
    return lzma_tree(rc, &lp[2 + (pos_state << 3)], 3);
  }
  if (!lzma_bit(rc, &lp[1])) {
    return 8 + lzma_tree(rc, &lp[2 + (LZ_POS_MAX << 3) + (pos_state << 3)], 3);
  }
  return 16 + lzma_tree(rc, &lp[2 + (LZ_POS_MAX << 4)], 8);
}

/*
** Decode a .lzma stream into out[0..out_size).  probs must point to
** LZMA_PROBS_BYTES of writable scratch memory.  Returns 0 on success, i.e.
** when exactly out_size bytes were produced.
*/
static int
lzma_decode(const unsigned char *in, unsigned long in_size,
            unsigned char *out, unsigned long out_size,
            lzma_prob *probs) {
  unsigned int lc, lp, pb, d;
  unsigned int state = 0;
  unsigned int rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
  unsigned long pos = 0;
  unsigned long nprobs;
  lzma_rc rc;

  if (in_size < LZMA_HEADER_SIZE + 5) {
    return -1;
  }

  d = in[0];
  if (d >= 9 * 5 * 5) {
    return -1;
  }
  lc = d % 9;
  d /= 9;
  lp = d % 5;
  pb = d / 5;
  if (lc + lp > LZMA_MAX_LCLP) {
    return -1;
  }

  nprobs = LZ_NUM_PROBS(lc + lp);
  {
    lzma_prob *p = probs;
    unsigned long n = nprobs;
    unsigned short v = 1u << 10;
    __asm__ __volatile__("rep stosw" : "+D"(p), "+c"(n) : "a"(v) : "memory");
  }

  rc.in = in + LZMA_HEADER_SIZE;
  rc.in_end = in + in_size;
  rc.range = 0xFFFFFFFFu;
  rc.code = 0;
  if (lzma_rc_byte(&rc) != 0) {
    return -1;
  }
  for (int i = 0; i < 4; i++) {
    rc.code = (rc.code << 8) | lzma_rc_byte(&rc);
  }

  while (pos < out_size) {
    unsigned int pos_state = pos & ((1u << pb) - 1);
    unsigned int len;

    if (!lzma_bit(&rc, &probs[LZ_IS_MATCH + (state << 4) + pos_state])) {
      /* literal */
      unsigned int prev = pos ? out[pos - 1] : 0;
      unsigned int lit = ((pos & ((1u << lp) - 1)) << lc) + (prev >> (8 - lc));
      lzma_prob *lprobs = &probs[LZ_LITERAL + 0x300 * lit];
      unsigned int sym = 1;

      if (state >= 7) {
        unsigned int match = out[pos - rep0 - 1];
        do {
          unsigned int mbit = (match >> 7) & 1;
          match <<= 1;
          unsigned int bit = lzma_bit(&rc, &lprobs[((1 + mbit) << 8) + sym]);
          sym = (sym << 1) | bit;
          if (mbit != bit) {
            break;
          }
        } while (sym < 0x100);
      }
      while (sym < 0x100) {
        sym = (sym << 1) | lzma_bit(&rc, &lprobs[sym]);
      }
      out[pos++] = (unsigned char)(sym - 0x100);
      state = state < 4 ? 0 : (state < 10 ? state - 3 : state - 6);
      continue;
    }

    if (lzma_bit(&rc, &probs[LZ_IS_REP + state])) {
      /* repeated match */
      if (pos == 0) {
        return -1;
      }
      if (!lzma_bit(&rc, &probs[LZ_IS_REP_G0 + state])) {
        if (!lzma_bit(&rc, &probs[LZ_IS_REP0_LONG + (state << 4) + pos_state])) {
          /* short rep: one byte at rep0 */
          state = state < 7 ? 9 : 11;
          out[pos] = out[pos - rep0 - 1];
          pos++;
          continue;
        }
      } else {
        unsigned int dist;
        if (!lzma_bit(&rc, &probs[LZ_IS_REP_G1 + state])) {
          dist = rep1;
        } else {
          if (!lzma_bit(&rc, &probs[LZ_IS_REP_G2 + state])) {
            dist = rep2;
          } else {
            dist = rep3;
            rep3 = rep2;
          }
          rep2 = rep1;
        }
        rep1 = rep0;
        rep0 = dist;
      }
      len = lzma_len(&rc, &probs[LZ_REP_LEN], pos_state);
      state = state < 7 ? 8 : 11;
    } else {
      /* simple match */
      unsigned int slot;

      rep3 = rep2;
      rep2 = rep1;
      rep1 = rep0;
      len = lzma_len(&rc, &probs[LZ_LEN], pos_state);
      state = state < 7 ? 7 : 10;

      slot = lzma_tree(&rc, &probs[LZ_POS_SLOT + ((len < 3 ? len : 3) << 6)], 6);
      if (slot < 4) {
        rep0 = slot;
      } else {
        unsigned int ndirect = (slot >> 1) - 1;
        rep0 = (2 | (slot & 1)) << ndirect;
        if (slot < 14) {
          rep0 += lzma_tree_rev(&rc, &probs[LZ_SPEC_POS + rep0 - slot], ndirect);
        } else {
          rep0 += lzma_direct(&rc, ndirect - 4) << 4;
          rep0 += lzma_tree_rev(&rc, &probs[LZ_ALIGN], 4);
        }
      }

      if (rep0 == 0xFFFFFFFFu) {
        break; /* end-of-stream marker */
      }
    }

    if (rep0 >= pos) {
      return -1;
    }

    len += 2;
    if (len > out_size - pos) {
      return -1;
    }
    /* byte-wise on purpose: source and destination may overlap */
    do {
      out[pos] = out[pos - rep0 - 1];
      pos++;
    } while (--len);
  }

  return pos == out_size ? 0 : -1;
}

#endif /* !_LZMA_DEC_H_ */
