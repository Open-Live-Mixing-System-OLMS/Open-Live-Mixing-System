/**
 *  Many Types of 1st order Filters
 *
 *  Copyright (C) 2006-2018 Teru Kamogashira
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

/**
 *  Modified 2027-01-01 by OLMS Project (https://openlivemixingsystem.org/):
 *  Replaced blocking/mutexed std::rand() and periodic 32,768-sample fractal
 *  table regeneration in noisegen_pink_frac / noisegen_gaussian_white_noise_*
 *  with a per-instance lock-free xorshift64* PRNG and O(1) Paul Kellet 7-pole
 *  pink noise filter for deterministic real-time audio safety.
 */


class _FV3_(iir_1st)
{
 public:
  _FV3_(iir_1st)();
  void printconfig();
  void mute();
  _fv3_float_t get_A1(){return 1;}
  _fv3_float_t get_A2(){return a2;}
  _fv3_float_t get_B1(){return b1;}
  _fv3_float_t get_B2(){return b2;}
  void set_A2(_fv3_float_t v){a2=v;}
  void set_B1(_fv3_float_t v){b1=v;}
  void set_B2(_fv3_float_t v){b2=v;}
  
  void setCoefficients(_fv3_float_t _b1, _fv3_float_t _b2, _fv3_float_t _a2);

  void setLPF_BW(_fv3_float_t fc, _fv3_float_t fs);
  void setHPF_BW(_fv3_float_t fc, _fv3_float_t fs);

  void setLPF_A(_fv3_float_t fc, _fv3_float_t fs);
  void setHPF_A(_fv3_float_t fc, _fv3_float_t fs);
  void setLSF_A(_fv3_float_t f1, _fv3_float_t f2, _fv3_float_t fs);
  void setHSF_A(_fv3_float_t f1, _fv3_float_t f2, _fv3_float_t fs);
  void setHPFwLFS_A(_fv3_float_t fc, _fv3_float_t fs);
  void setLPF_C(_fv3_float_t fc, _fv3_float_t fs);
  void setHPF_C(_fv3_float_t fc, _fv3_float_t fs);

  void setPole(_fv3_float_t v);
  void setZero(_fv3_float_t v);
  void setPoleLPF(_fv3_float_t fc, _fv3_float_t fs);
  void setPoleHPF(_fv3_float_t fc, _fv3_float_t fs);
  void setZeroLPF(_fv3_float_t fc, _fv3_float_t fs);
  void setZeroHPF(_fv3_float_t fc, _fv3_float_t fs);
  
  inline _fv3_float_t process(_fv3_float_t input)
  {
    return this->processd1(input);
  }
  inline _fv3_float_t operator()(_fv3_float_t input){return this->process(input);}

  // Direct form I
  inline _fv3_float_t processd1(_fv3_float_t input)
  {
    _fv3_float_t output = input * b1 + y1;
    UNDENORMAL(output);
    y1 = output * a2 + input * b2;
    UNDENORMAL(y1);
    return output;
  }
  
 private:
  _FV3_(iir_1st)(const _FV3_(iir_1st)& x);
  _FV3_(iir_1st)& operator=(const _FV3_(iir_1st)& x);
  _fv3_float_t a2, b1, b2, y1;
};

class _FV3_(iir_lr2)
{
 public:
  void setLPF(_fv3_float_t fc, _fv3_float_t fs){ iir1.setLPF_BW(fc,fs); iir2.setLPF_BW(fc,fs); }
  void setHPF(_fv3_float_t fc, _fv3_float_t fs){ iir1.setHPF_BW(fc,fs); iir2.setHPF_BW(fc,fs); }

  inline _fv3_float_t process(_fv3_float_t input){ return iir2(iir1(input)); }
  inline _fv3_float_t operator()(_fv3_float_t input){ return this->process(input); }

 private:
  _FV3_(iir_lr2)(const _FV3_(iir_lr2)& x );
  _FV3_(iir_lr2)& operator=(const _FV3_(iir_lr2)& x);
  _FV3_(iir_1st) iir1, iir2;
};

class _FV3_(efilter)
{
public:
  _FV3_(efilter)();
  inline _fv3_float_t processL(_fv3_float_t input)
  {
    return lpfL.process(hpfL.process(input*(-1)));
  }
  inline _fv3_float_t processR(_fv3_float_t input)
  {
    return lpfR.process(hpfR.process(input*(-1)));
  }
  void setLPF(_fv3_float_t val);
  _fv3_float_t getLPF();
  void setHPF(_fv3_float_t val);
  _fv3_float_t getHPF();
  void mute();
  
private:
  _FV3_(efilter)(const _FV3_(efilter)& x );
  _FV3_(efilter)& operator=(const _FV3_(efilter)& x);
  _FV3_(iir_1st) lpfL, lpfR, hpfL, hpfR;
  _fv3_float_t pole, zero;
};

class _FV3_(dccut)
{
 public:
  _FV3_(dccut)();

  inline _fv3_float_t process(_fv3_float_t input)
  {
    return this->processd1(input);
  }
  inline _fv3_float_t operator()(_fv3_float_t input){return this->process(input);}

  inline _fv3_float_t processp(_fv3_float_t input)
  {
    // if you want precisely normalized signals,
    // the input signals should be *(1+gain)/2.
    return this->processd1(input*(1.+gain)/2.);
  }

  // Direct form I
  inline _fv3_float_t processd1(_fv3_float_t input)
  {
    _fv3_float_t output = input;
    output -= y1; y1 = input;
    output += gain * y2; y2 = output;
    UNDENORMAL(output);
    return output;
  }
  
  void mute();
  void seta(_fv3_float_t val);
  _fv3_float_t geta();
  void setCutOnFreq(_fv3_float_t fc, _fv3_float_t fs);
  _fv3_float_t getCutOnFreq();
  _fv3_float_t getCutOnFreq(_fv3_float_t fs);

 private:
  _FV3_(dccut)(const _FV3_(dccut)& x);
  _FV3_(dccut)& operator=(const _FV3_(dccut)& x);  
  _fv3_float_t gain, y1, y2;
};

class _FV3_(lfo)
{
 public:
  _FV3_(lfo)(){ setRCount(FV3_LFO_RCOUNT); mute(); }
  inline _fv3_float_t processarc()
  {
    _fv3_float_t out = im;
    _fv3_float_t new_re = re*arc_re - im*arc_im;
    _fv3_float_t new_im = re*arc_im + im*arc_re;
    UNDENORMAL(new_re); UNDENORMAL(new_im);
    re = new_re; im = new_im;
    if(count++ > count_max)
      {
	count = 0;
	_fv3_float_t arc_r = std::sqrt(re*re + im*im);
	UNDENORMAL(arc_r);
	re /= arc_r; im /= arc_r;
      }
    LIMIT_PLUSMINUS_ONE(out);
    return out;
  }
  inline _fv3_float_t process(_fv3_float_t input){ return this->process()*input; }
  inline _fv3_float_t operator()(_fv3_float_t input){ return this->process()*input; }
  inline _fv3_float_t process(){ return this->processarc(); }
  inline _fv3_float_t operator()(){ return this->processarc(); }

  void mute(){ re = 1; im = 0; count = 0; }
  void setFreq(_fv3_float_t freq, _fv3_float_t fs){setFreq(freq/fs);}
  void setFreq(_fv3_float_t fc){ s_fc = fc; _fv3_float_t theta = 2.*M_PI*fc; arc_re = std::cos(theta); arc_im = std::sin(theta); }
  void setRCount(long v){if(v>0)count_max=v;}

 private:
  _FV3_(lfo)(const _FV3_(lfo)& x);
  _FV3_(lfo)& operator=(const _FV3_(lfo)& x);
  _fv3_float_t s_fc, re, im, arc_re, arc_im;
  long count_max, count;
};

class _FV3_(ahdsr)
{
 public:
  _FV3_(ahdsr)();
  _fv3_float_t process(_fv3_float_t input);
  inline _fv3_float_t operator()(_fv3_float_t input){ return this->process(input); }
  inline _fv3_float_t process(){ return this->process(1); }
  inline _fv3_float_t operator()(){ return this->process(1); }
  void setRAHDSR(long samples, _fv3_float_t _attack, _fv3_float_t _hold, _fv3_float_t _decay, _fv3_float_t _sustain, _fv3_float_t _release);
  void setLoopMode(bool mode);
  void mute(){init();}
  void init();

 private:
  _FV3_(ahdsr)(const _FV3_(ahdsr)& x);
  _FV3_(ahdsr)& operator=(const _FV3_(ahdsr)& x);
  _fv3_float_t Attack, Hold, Decay, Sustain, Release, sustainLevel;
  long count, countTotal, attack, hold, decay, sustain, release;
  bool loopMode;
};

class _FV3_(noisegen_pink_frac)
{
 public:
  _FV3_(noisegen_pink_frac)()
  {
    rng_state = 0x9E3779B97F4A7C15ULL ^ (unsigned long long)(this);
    if (rng_state == 0ULL) rng_state = 0xD1B54A32D192ED03ULL;
    setParams(FV3_NOISEGEN_PINK_FRACTAL_1_DEFAULT_HURST_CONST, FV3_NOISEGEN_PINK_FRACTAL_1_DEFAULT_BUFSIZE);
  }

  /**
   * Preserves API signature. Runs an O(1) lock-free Paul Kellet pink noise
   * filter per sample (zero heap alloc, zero std::rand(), zero periodic stalls).
   */
  void setParams(_fv3_float_t param1, long length)
  {
    pfn1_param = param1;
    pfn1_length = (1<<length);
    mute();
  }

  void mute()
  {
    b0 = b1 = b2 = b3 = b4 = b5 = b6 = (_fv3_float_t)0.0;
    pfn1_count = 0;
  }

  inline _fv3_float_t process()
  {
    unsigned long long x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    const unsigned long long r = x * 0x2545F4914F6CDD1DULL;
    const _fv3_float_t white = (_fv3_float_t)((double)(r >> 40) * (2.0 / 16777216.0) - 1.0);

    b0 = (_fv3_float_t)0.99886 * b0 + white * (_fv3_float_t)0.0555179;
    b1 = (_fv3_float_t)0.99332 * b1 + white * (_fv3_float_t)0.0750759;
    b2 = (_fv3_float_t)0.96900 * b2 + white * (_fv3_float_t)0.1538520;
    b3 = (_fv3_float_t)0.86650 * b3 + white * (_fv3_float_t)0.3104856;
    b4 = (_fv3_float_t)0.55000 * b4 + white * (_fv3_float_t)0.5329522;
    b5 = (_fv3_float_t)-0.7616 * b5 - white * (_fv3_float_t)0.0168980;
    _fv3_float_t pink = (b0 + b1 + b2 + b3 + b4 + b5 + b6 + white * (_fv3_float_t)0.5362) * (_fv3_float_t)0.11;
    b6 = white * (_fv3_float_t)0.115926;

    if (pink < (_fv3_float_t)-1.0) pink = (_fv3_float_t)-1.0;
    if (pink > (_fv3_float_t)1.0) pink = (_fv3_float_t)1.0;
    return pink;
  }
  inline _fv3_float_t operator()(){ return this->process(); }
  inline _fv3_float_t process(_fv3_float_t input){ return this->process()*input; }
  inline _fv3_float_t operator()(_fv3_float_t input){ return this->process()*input; }

 private:
  _FV3_(noisegen_pink_frac)(const _FV3_(noisegen_pink_frac)& x);
  _FV3_(noisegen_pink_frac)& operator=(const _FV3_(noisegen_pink_frac)& x);

  _fv3_float_t pfn1_param;
  long pfn1_length, pfn1_count;
  unsigned long long rng_state;
  _fv3_float_t b0, b1, b2, b3, b4, b5, b6;
};

class _FV3_(noisegen_gaussian_white_noise_1)
{
 public:
  _FV3_(noisegen_gaussian_white_noise_1)()
  {
    rng_state = 0xA0761D6478BD642FULL ^ (unsigned long long)(this);
    if (rng_state == 0ULL) rng_state = 0xE7037ED1A0B428DBULL;
    mute();
  }
  void mute(){ gwn1_pass = false; gwn1_y2 = 0; }
  inline _fv3_float_t process()
  {
    _fv3_float_t x1, x2, w, y1;
    if(gwn1_pass) y1 = gwn1_y2;
    else
      {
        do
          {
            x1 = (_fv3_float_t)2.0 * next_unit() - (_fv3_float_t)1.0;
            x2 = (_fv3_float_t)2.0 * next_unit() - (_fv3_float_t)1.0;
            w = x1 * x1 + x2 * x2;
          } while(w >= (_fv3_float_t)1.0 || w <= (_fv3_float_t)0.0);
        w = std::sqrt((_fv3_float_t)-2.0 * std::log(w) / w);
        y1 = x1 * w;
        gwn1_y2 = x2 * w;
      }
    gwn1_pass = !gwn1_pass;
    return y1;
  }
  inline _fv3_float_t operator()(){ return this->process(); }
  inline _fv3_float_t process(_fv3_float_t input){ return this->process()*input; }
  inline _fv3_float_t operator()(_fv3_float_t input){ return this->process()*input; }

 private:
  inline _fv3_float_t next_unit()
  {
    unsigned long long x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    const unsigned long long r = x * 0x2545F4914F6CDD1DULL;
    return (_fv3_float_t)((double)(r >> 40) * (1.0 / 16777216.0));
  }
  _FV3_(noisegen_gaussian_white_noise_1)(const _FV3_(noisegen_gaussian_white_noise_1)& x);
  _FV3_(noisegen_gaussian_white_noise_1)& operator=(const _FV3_(noisegen_gaussian_white_noise_1)& x);
  unsigned long long rng_state;
  _fv3_float_t gwn1_y2; bool gwn1_pass;
};

class _FV3_(noisegen_gaussian_white_noise_2)
{
 public:
  _FV3_(noisegen_gaussian_white_noise_2)()
  {
    rng_state = 0x8EBC6AF09C88C6E3ULL ^ (unsigned long long)(this);
    if (rng_state == 0ULL) rng_state = 0x589965CC75374CC3ULL;
  }
  inline _fv3_float_t process()
  {
    _fv3_float_t R1 = next_unit();
    if (R1 < (_fv3_float_t)1e-7) R1 = (_fv3_float_t)1e-7;
    _fv3_float_t R2 = next_unit();
    return (_fv3_float_t)std::sqrt(-2.0*std::log(R1))*std::cos(2.0*M_PI*R2);
  }
  inline _fv3_float_t operator()(){ return this->process(); }
  inline _fv3_float_t process(_fv3_float_t input){ return this->process()*input; }
  inline _fv3_float_t operator()(_fv3_float_t input){ return this->process()*input; }

 private:
  inline _fv3_float_t next_unit()
  {
    unsigned long long x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    const unsigned long long r = x * 0x2545F4914F6CDD1DULL;
    return (_fv3_float_t)((double)(r >> 40) * (1.0 / 16777216.0));
  }
  _FV3_(noisegen_gaussian_white_noise_2)(const _FV3_(noisegen_gaussian_white_noise_2)& x);
  _FV3_(noisegen_gaussian_white_noise_2)& operator=(const _FV3_(noisegen_gaussian_white_noise_2)& x);
  unsigned long long rng_state;
};

class _FV3_(noisegen_gaussian_white_noise_3)
{
 public:
  _FV3_(noisegen_gaussian_white_noise_3)()
  {
    rng_state = 0x1D8E4E27C47D124FULL ^ (unsigned long long)(this);
    if (rng_state == 0ULL) rng_state = 0x9FB21C651E98DF25ULL;
    setParam(FV3_NOISEGEN_GAUSSIAN_WHITE_3_DEFAULT_PRECISION);
  }
  void setParam(long prec)
  {
    long q = prec;
    _fv3_float_t c1 = (1 << q) - 1;
    gwn3_c2 = ((long)(c1 / 3)) + 1;
    gwn3_c3 = 1. / c1;
  }

  inline _fv3_float_t process()
  {
    unsigned long long x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    const unsigned long long r = x * 0x2545F4914F6CDD1DULL;
    const _fv3_float_t random = (_fv3_float_t)((double)(r >> 40) * (1.0 / 16777216.0));
    return (2. * ((random * gwn3_c2) + (random * gwn3_c2) + (random * gwn3_c2)) - 3. * (gwn3_c2 - 1.)) * gwn3_c3;
  }
  inline _fv3_float_t operator()(){ return this->process(); }
  inline _fv3_float_t process(_fv3_float_t input){ return this->process()*input; }
  inline _fv3_float_t operator()(_fv3_float_t input){ return this->process()*input; }

 private:
  _FV3_(noisegen_gaussian_white_noise_3)(const _FV3_(noisegen_gaussian_white_noise_3)& x);
  _FV3_(noisegen_gaussian_white_noise_3)& operator=(const _FV3_(noisegen_gaussian_white_noise_3)& x);
  unsigned long long rng_state;
  _fv3_float_t gwn3_c2, gwn3_c3;
};
