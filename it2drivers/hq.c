/*
** ---- Custom (non-IT2) high quality floating-point driver ----
**
** Behaves like the SB16 MMX driver when it comes to filter clamping
** and bidi loop wrapping.
**
** Features:
** - 8-tap windowed-sinc interpolation
** - Stereo sample support
** - 32.32 fixed-point sampling precision
** - Ended non-looping samples are ramped out, like the WAV writer driver
** - Supports ModPlug Tracker extended filter range
*/

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../it_structs.h"
#include "../it_music.h" // Update(), PI, ASSERT()
#include "hq_m.h"
#include "hq_fixsample.h"
#include "zerovol.h"

// Higher is better. 14 is max for audio output rates of >=32kHz.
#define FREQ_MUL_EXTRA_BITS 14

#define CLAMP(x, low, high) (((x) > (high)) ? (high) : (((x) < (low)) ? (low) : (x)))

#define BPM_FRAC_BITS 31 /* one free bit needed for overflow test */
#define BPM_FRAC_SCALE (1UL << BPM_FRAC_BITS)
#define BPM_FRAC_MASK (BPM_FRAC_SCALE-1)

#define INITIAL_NOISE_SEED 0x12345000

static uint16_t MixVolume;
static int32_t RealBytesToMix, BytesToMix, MixTransferRemaining, MixTransferOffset, FreqMulVal;
static uint32_t BytesToMixFractional, CurrentFractional, NoiseSeed = INITIAL_NOISE_SEED;
static uint32_t SamplesPerTickInt[(MAX_BPM-MIN_BPM)+1], SamplesPerTickFrac[(MAX_BPM-MIN_BPM)+1];
static float MixGain = 32768.0f, *fMixBuffer, fLastClickRemovalLeft, fLastClickRemovalRight, fPrevNoiseL, fPrevNoiseR;

void setHQDriverMixGain(void)
{
	MixGain = 32768.0f;

	/* We need to change the mixing gain if the module came from
	** ModPlug Tracker.
	*/

	// table from OpenMPT, with normalization edit
	static const float PreAmpTable[16] =
	{
		64.0f/0x60, 64.0f/0x60, 64.0f/0x60, 64.0f/0x70, // 0-7
		64.0f/0x80, 64.0f/0x88, 64.0f/0x90, 64.0f/0x98, // 8-15
		64.0f/0xA0, 64.0f/0xA4, 64.0f/0xA8, 64.0f/0xAC, // 16-23
		64.0f/0xB0, 64.0f/0xB4, 64.0f/0xB8, 64.0f/0xBC  // 24-31
	};

	if ((Song.Header.Cwtv == 0x0214 && Song.Header.Cmwt == 0x0202) ||
		(Song.Header.Cwtv == 0x0217 && Song.Header.Cmwt == 0x0200))
	{
		// find highest used channel

		int32_t highestChannel = 0;

		uint8_t maskvar[128];
		memset(maskvar, 0, sizeof (maskvar));

		pattern_t *pat = Song.Patt;
		for (int32_t i = 0; i < Song.Header.PatNum; i++, pat++)
		{
			uint8_t *p = pat->PackedData;
			if (p == NULL || pat->Rows == 0)
				continue;

			uint16_t row = 0;
			while (true)
			{
				uint8_t byte = *p++;
				if (byte == 0)
				{
					if (++row >= pat->Rows)
						break;
				}
				else
				{
					uint8_t ch = (byte - 1) & 127;
					if (ch > highestChannel)
						highestChannel = ch;

					if (highestChannel > 31)
					{
						highestChannel = 31;
						break;
					}

					if (byte & 0x80)
						maskvar[ch] = *p++;

					if (maskvar[ch] & 1) p++;
					if (maskvar[ch] & 2) p++;
					if (maskvar[ch] & 4) p++;
					if (maskvar[ch] & 8) p += 2;
				}
			}

			if (highestChannel >= 31)
				break;
		}

		MixGain *= PreAmpTable[highestChannel / 2];
	}
}

// zeroth-order modified Bessel function of the first kind (series approximation)
static inline double besselI0(double z)
{
	double s = 1.0, ds = 1.0, d = 2.0;
	const double zz = z * z;

	do
	{
		ds *= zz / (d * d);
		s += ds;
		d += 2.0;
	}
	while (ds > s*(1E-11));

	return s;
}

static inline double sinc(double x, double cutoff)
{
	if (x == 0.0)
	{
		return cutoff;
	}
	else
	{
		x *= MY_PI;
		return sin(cutoff * x) / x;
	}
}

static bool CreateWindowedSincKernel(void)
{
	double tapBuffer[SINC_WIDTH];

	Driver.fSincLUT = (float *)malloc(SINC_PHASES * SINC_WIDTH * sizeof (float));
	if (Driver.fSincLUT == NULL)
		return false;

	const double besselI0BetaMul = 1.0 / besselI0(SINC_KAISER_BETA);

#define KAISER_XMUL (1.0 / (SINC_WIDTH / 2))
#define CENTER_TAP ((SINC_WIDTH / 2) - 1)

	float *fLUTPtr = Driver.fSincLUT;
	for (int32_t i = 0; i < SINC_PHASES; i++)
	{
		const double phase = i * (1.0 / SINC_PHASES);

		double tapSum = 0.0;
		for (int32_t j = 0; j < SINC_WIDTH; j++)
		{
			const double x = (j - CENTER_TAP) - phase;

			// Kaiser-Bessel window
			const double n = x * KAISER_XMUL;
			const double window = (fabs(n) < 1.0) ? (besselI0(SINC_KAISER_BETA * sqrt(1.0 - n * n)) * besselI0BetaMul) : 0.0;

			const double wsinc = sinc(x, SINC_CUTOFF) * window;
			tapBuffer[j] = wsinc;
			tapSum += wsinc;
		}

		// normalize for unity gain before storing taps
		const double tapScale = 1.0 / tapSum;
		for (int32_t j = 0; j < SINC_WIDTH; j++)
			*fLUTPtr++ = (float)(tapBuffer[j] * tapScale);
	}

	return true;
}

static void HQ_MixSamples(void)
{
	MixTransferOffset = 0;

	RealBytesToMix = BytesToMix;

	CurrentFractional += BytesToMixFractional;
	if (CurrentFractional >= BPM_FRAC_SCALE)
	{
		CurrentFractional &= BPM_FRAC_MASK;
		RealBytesToMix++;
	}

	// click removal (also clears buffer)
	float *fMixBufPtr = fMixBuffer;
	for (int32_t i = 0; i < RealBytesToMix; i++)
	{
		*fMixBufPtr++ = fLastClickRemovalLeft;
		*fMixBufPtr++ = fLastClickRemovalRight;

		fLastClickRemovalLeft  -= fLastClickRemovalLeft  * (1.0f / 4096.0f);
		fLastClickRemovalRight -= fLastClickRemovalRight * (1.0f / 4096.0f);
	}

	slaveChn_t *sc = sChn;
	for (uint32_t i = 0; i < Driver.NumChannels; i++, sc++)
	{
		if (!(sc->Flags & SF_CHAN_ON) || sc->Smp == 100)
			continue;

		sample_t *s = sc->SmpPtr;
		ASSERT(s != NULL);

		if (sc->Flags & SF_NOTE_STOP) // note cut
		{
			sc->Flags &= ~SF_CHAN_ON;

			sc->FinalVol32768 = 0;
			sc->Flags |= SF_UPDATE_MIXERVOL;
		}

		if (sc->Flags & SF_FREQ_CHANGE)
		{
			if ((uint32_t)sc->Frequency >= INT32_MAX/2) // non-IT2 limit, but required for safety
			{
				sc->Flags = SF_NOTE_STOP;
				if (!(sc->HostChnNum & CHN_DISOWNED))
					((hostChn_t *)sc->HostChnPtr)->Flags &= ~HF_CHAN_ON; // turn off channel

				continue;
			}

			// mixer delta (32.32fp)
			sc->Delta64 = ((int64_t)sc->Frequency * FreqMulVal) >> FREQ_MUL_EXTRA_BITS;
		}

		if (sc->Flags & SF_NEW_NOTE)
		{
			sc->fOldLeftVolume = sc->fOldRightVolume = 0.0f;

			sc->fCurrVolL = sc->fCurrVolR = 0.0f; // ramp in current voice (old note is ramped out in another voice)

			// clear filter state and filter coeffs
			sc->fOldSamples[0] = sc->fOldSamples[1] = sc->fOldSamples[2] = sc->fOldSamples[3] = 0.0f;
			sc->fFiltera = 1.0f;
			sc->fFilterb = sc->fFilterc = 0.0f;
		}

		if (sc->Flags & (SF_UPDATE_MIXERVOL | SF_LOOP_CHANGED | SF_PAN_CHANGED))
		{
			uint8_t FilterQ;

			if (sc->HostChnNum & CHN_DISOWNED)
			{
				FilterQ = sc->MIDIBank >> 8; // if disowned, use channel filters
			}
			else
			{
				uint8_t filterCutOff = Driver.FilterParameters[sc->HostChnNum];
				FilterQ = Driver.FilterParameters[64+sc->HostChnNum];

				sc->VolEnvState.CurNode = (filterCutOff << 8) | (sc->VolEnvState.CurNode & 0x00FF);
				sc->MIDIBank = (FilterQ << 8) | (sc->MIDIBank & 0x00FF);
			}

			// FilterEnvVal (0..255) * CutOff (0..127)
			const uint16_t FilterFreqValue = (sc->MIDIBank & 0x00FF) * (uint8_t)((uint16_t)sc->VolEnvState.CurNode >> 8);
			if (FilterFreqValue != 127*255 || FilterQ != 0)
			{
				ASSERT(FilterFreqValue <= 127*255 && FilterQ <= 127);
				const float r = exp2f((float)FilterFreqValue * Driver.FreqParameterMultiplier) * Driver.FreqMultiplier;
				const float p = Driver.QualityFactorTable[FilterQ];
				const float d = (p * r) + (p - 1.0f);
				const float e = r * r;

				sc->fFiltera = 1.0f / (1.0f + d + e);
				sc->fFilterb = (d + e + e) * sc->fFiltera;
				sc->fFilterc = 1.0f - sc->fFiltera - sc->fFilterb;
			}

			if (sc->Flags & SF_CHN_MUTED)
			{
				sc->fLeftVolume = sc->fRightVolume = 0.0f;
			}
			else
			{
				const int32_t Vol = sc->FinalVol32768 * MixVolume;
				if (!(Song.Header.Flags & ITF_STEREO)) // mono?
				{
					sc->fLeftVolume = sc->fRightVolume = Vol * (1.0f / (32768.0f * 128.0f));
				}
				else if (sc->FinalPan == PAN_SURROUND)
				{
					sc->fLeftVolume = sc->fRightVolume = Vol * (0.5f / (32768.0f * 128.0f));
				}
				else // normal (panned)
				{
					sc->fLeftVolume  = ((int32_t)(64-sc->FinalPan) * Vol) * (1.0f / (64.0f * 32768.0f * 128.0f));
					sc->fRightVolume = ((int32_t)(   sc->FinalPan) * Vol) * (1.0f / (64.0f * 32768.0f * 128.0f));
				}
			}
		}

		// just in case (shouldn't happen)
		if (sc->Delta64 == 0)
			continue;

		uint32_t MixBlockSize = RealBytesToMix;
		const bool FilterActive = (sc->fFilterb > 0.0f) || (sc->fFilterc > 0.0f);

		if (sc->fLeftVolume == 0.0f && sc->fRightVolume == 0.0f &&
			sc->fOldLeftVolume <= 0.000001f && sc->fOldRightVolume <= 0.000001f &&
			!FilterActive)
		{
			// use position update routine (zero voice volume and no filter)

			const uint32_t LoopLength = sc->LoopEnd - sc->LoopBegin; // also length for non-loopers
			if ((int32_t)LoopLength > 0)
			{
				if (sc->LoopMode == LOOP_PINGPONG)
					UpdatePingPongLoopHQ(sc, MixBlockSize);
				else if (sc->LoopMode == LOOP_FORWARDS)
					UpdateForwardsLoopHQ(sc, MixBlockSize);
				else
					UpdateNoLoopHQ(sc, MixBlockSize);
			}
		}
		else // regular mixing
		{
			const bool Surround = (sc->FinalPan == PAN_SURROUND);
			const bool Stereo = !!(s->Flags & SMPF_STEREO);
			
			MixFunc_t Mix = HQ_MixFunctionTables[(FilterActive << 3) + (Stereo << 2) + (Surround << 1) + sc->SmpIs16Bit];
			ASSERT(Mix != NULL);

			const uint32_t LoopLength = sc->LoopEnd - sc->LoopBegin; // also actual length for non-loopers
			if ((int32_t)LoopLength > 0)
			{
				float *fMixBufferPtr = fMixBuffer;
				if (sc->LoopMode == LOOP_PINGPONG)
				{
					while (MixBlockSize > 0)
					{
						uint32_t NewLoopPos, SamplesToMix;

						if (sc->LoopDirection == DIR_BACKWARDS)
						{
							if (sc->SamplingPosition == sc->LoopBegin)
							{
								sc->LoopDirection = DIR_FORWARDS;
								sc->Frac64 = (uint32_t)(0 - sc->Frac64);
								SamplesToMix = (sc->LoopEnd - 1) - sc->SamplingPosition;
								SamplesToMix = (uint32_t)(((((uint64_t)SamplesToMix << 32) | ((uint32_t)sc->Frac64 ^ UINT32_MAX)) / sc->Delta64) + 1);
								Driver.Delta64 = sc->Delta64;
							}
							else
							{
								SamplesToMix = sc->SamplingPosition - (sc->LoopBegin + 1);
								SamplesToMix = (uint32_t)(((((uint64_t)SamplesToMix << 32) | (uint32_t)sc->Frac64) / sc->Delta64) + 1);
								Driver.Delta64 = 0 - sc->Delta64;
							}
						}
						else // forwards
						{
							SamplesToMix = (sc->LoopEnd - 1) - sc->SamplingPosition;
							SamplesToMix = (uint32_t)(((((uint64_t)SamplesToMix << 32) | ((uint32_t)sc->Frac64 ^ UINT32_MAX)) / sc->Delta64) + 1);
							Driver.Delta64 = sc->Delta64;
						}

						if (SamplesToMix > MixBlockSize)
							SamplesToMix = MixBlockSize;

						fixSamplesPingpong(s, sc); // for interpolation taps
						Mix(sc, fMixBufferPtr, SamplesToMix);
						unfixSamplesPingpong(s, sc); // for interpolation taps

						MixBlockSize -= SamplesToMix;
						fMixBufferPtr += SamplesToMix << 1;

						if (sc->LoopDirection == DIR_BACKWARDS)
						{
							if (sc->SamplingPosition <= sc->LoopBegin)
							{
								NewLoopPos = (uint32_t)(sc->LoopBegin - sc->SamplingPosition) % (LoopLength << 1);
								if (NewLoopPos >= LoopLength)
								{
									sc->SamplingPosition = (sc->LoopEnd - 1) - (NewLoopPos - LoopLength);

									if (sc->SamplingPosition == sc->LoopBegin)
									{
										sc->LoopDirection = DIR_FORWARDS;
										sc->Frac64 = (uint32_t)(0 - sc->Frac64);
									}
								}
								else
								{
									sc->LoopDirection = DIR_FORWARDS;
									sc->SamplingPosition = sc->LoopBegin + NewLoopPos;
									sc->Frac64 = (uint32_t)(0 - sc->Frac64);
								}

								sc->HasLooped = true;
							}
						}
						else // forwards
						{
							if ((uint32_t)sc->SamplingPosition >= (uint32_t)sc->LoopEnd)
							{
								NewLoopPos = (uint32_t)(sc->SamplingPosition - sc->LoopEnd) % (LoopLength << 1);
								if (NewLoopPos >= LoopLength)
								{
									sc->SamplingPosition = sc->LoopBegin + (NewLoopPos - LoopLength);
								}
								else
								{
									sc->SamplingPosition = (sc->LoopEnd - 1) - NewLoopPos;
									if (sc->SamplingPosition != sc->LoopBegin)
									{
										sc->LoopDirection = DIR_BACKWARDS;
										sc->Frac64 = (uint32_t)(0 - sc->Frac64);
									}
								}

								sc->HasLooped = true;
							}
						}
					}
				}
				else if (sc->LoopMode == LOOP_FORWARDS)
				{
					while (MixBlockSize > 0)
					{
						uint32_t SamplesToMix = (sc->LoopEnd - 1) - sc->SamplingPosition;
						SamplesToMix = (uint32_t)(((((uint64_t)SamplesToMix << 32) | ((uint32_t)sc->Frac64 ^ UINT32_MAX)) / sc->Delta64) + 1);
						Driver.Delta64 = sc->Delta64;

						if (SamplesToMix > MixBlockSize)
							SamplesToMix = MixBlockSize;

						fixSamplesFwdLoop(s, sc); // for interpolation taps
						Mix(sc, fMixBufferPtr, SamplesToMix);
						unfixSamplesFwdLoop(s, sc); // for interpolation taps

						MixBlockSize -= SamplesToMix;
						fMixBufferPtr += SamplesToMix << 1;

						if ((uint32_t)sc->SamplingPosition >= (uint32_t)sc->LoopEnd)
						{
							sc->SamplingPosition = sc->LoopBegin + ((uint32_t)(sc->SamplingPosition - sc->LoopEnd) % LoopLength);
							sc->HasLooped = true;
						}
					}
				}
				else // no loop
				{
					while (MixBlockSize > 0)
					{
						uint32_t SamplesToMix = (sc->LoopEnd - 1) - sc->SamplingPosition;
						SamplesToMix = (uint32_t)(((((uint64_t)SamplesToMix << 32) | ((uint32_t)sc->Frac64 ^ UINT32_MAX)) / sc->Delta64) + 1);
						Driver.Delta64 = sc->Delta64;

						if (SamplesToMix > MixBlockSize)
							SamplesToMix = MixBlockSize;

						fixSamplesNoLoop(s, sc); // for interpolation taps
						Mix(sc, fMixBufferPtr, SamplesToMix);

						MixBlockSize -= SamplesToMix;
						fMixBufferPtr += SamplesToMix << 1;

						if ((uint32_t)sc->SamplingPosition >= (uint32_t)sc->LoopEnd)
						{
							sc->Flags = SF_NOTE_STOP;
							if (!(sc->HostChnNum & CHN_DISOWNED))
								((hostChn_t *)sc->HostChnPtr)->Flags &= ~HF_CHAN_ON;

							// sample ended, ramp out very last sample point for the remaining samples
							for (; MixBlockSize > 0; MixBlockSize--)
							{
								*fMixBufferPtr++ += Driver.fLastLeftValue;
								*fMixBufferPtr++ += Driver.fLastRightValue;

								Driver.fLastLeftValue  -= Driver.fLastLeftValue  * (1.0f / 4096.0f);
								Driver.fLastRightValue -= Driver.fLastRightValue * (1.0f / 4096.0f);
							}

							// update anti-click value for next mixing session
							fLastClickRemovalLeft  += Driver.fLastLeftValue;
							fLastClickRemovalRight += Driver.fLastRightValue;

							break;
						}
					}
				}
			}

			sc->fOldLeftVolume = sc->fCurrVolL;
			if (!Surround)
				sc->fOldRightVolume = sc->fCurrVolR;
		}

		// clear some flags
		sc->Flags &= ~(SF_RECALC_PAN      | SF_RECALC_VOL | SF_FREQ_CHANGE |
		               SF_UPDATE_MIXERVOL | SF_NEW_NOTE   | SF_NOTE_STOP   |
		               SF_LOOP_CHANGED    | SF_PAN_CHANGED);
	}
}

static void HQ_SetTempo(uint8_t Tempo)
{
	if (Tempo < MIN_BPM)
		Tempo = MIN_BPM;

	const uint32_t index = Tempo - MIN_BPM;

	BytesToMix = SamplesPerTickInt[index];
	BytesToMixFractional = SamplesPerTickFrac[index];
}

static void HQ_SetMixVolume(uint8_t Vol)
{
	MixVolume = Vol;
	RecalculateAllVolumes();
}

static void HQ_ResetMixer(void)
{
	MixTransferRemaining = 0;
	MixTransferOffset = 0;
	CurrentFractional = 0;
	NoiseSeed = INITIAL_NOISE_SEED;
	fLastClickRemovalLeft = fLastClickRemovalRight = 0.0f;
	fPrevNoiseL = fPrevNoiseR = 0.0f;
}

static inline float GetRPDFNoise(void) // -0.5f .. 0.5f
{
	// LCG 32-bit random
	NoiseSeed *= 134775813;
	NoiseSeed++;

	return (float)(int32_t)NoiseSeed * (float)(1.0 / (UINT32_MAX+1.0));
}

static int32_t HQ_PostMix(int16_t *AudioOut16, int32_t SamplesToOutput)
{
	int32_t Out16;
	float fOut, fNoise;

	int32_t SamplesTodo = (SamplesToOutput == 0) ? RealBytesToMix : SamplesToOutput;
	for (int32_t i = 0; i < SamplesTodo; i++)
	{
		// left channel - high-pass TPDF dither
		fNoise = GetRPDFNoise();
		fOut = fMixBuffer[MixTransferOffset++] * MixGain;
		fOut += fNoise - fPrevNoiseL; // add dither (-1.0f .. 1.0f)
		fPrevNoiseL = fNoise;
		Out16 = (int32_t)roundf(fOut);
		*AudioOut16++ = (int16_t)CLAMP(Out16, INT16_MIN, INT16_MAX);

		// right channel - high-pass TPDF dither
		fNoise = GetRPDFNoise();
		fOut = fMixBuffer[MixTransferOffset++] * MixGain;
		fOut += fNoise - fPrevNoiseR; // add dither (-1.0f .. 1.0f)
		fPrevNoiseR = fNoise;
		Out16 = (int32_t)roundf(fOut);
		*AudioOut16++ = (int16_t)CLAMP(Out16, INT16_MIN, INT16_MAX);
	}

	return SamplesTodo;
}

static void HQ_Mix(int32_t numSamples, int16_t *audioOut)
{
	int32_t SamplesLeft = numSamples;
	while (SamplesLeft > 0)
	{
		if (MixTransferRemaining == 0)
		{
			Update();
			HQ_MixSamples();
			MixTransferRemaining = RealBytesToMix;
		}

		int32_t SamplesToTransfer = SamplesLeft;
		if (SamplesToTransfer > MixTransferRemaining)
			SamplesToTransfer = MixTransferRemaining;

		HQ_PostMix(audioOut, SamplesToTransfer);
		audioOut += SamplesToTransfer * 2;

		MixTransferRemaining -= SamplesToTransfer;
		SamplesLeft -= SamplesToTransfer;
	}
}

static void HQ_CloseDriver(void)
{
	if (fMixBuffer != NULL)
	{
		free(fMixBuffer);
		fMixBuffer = NULL;
	}

	if (Driver.fSincLUT != NULL)
	{
		free(Driver.fSincLUT);
		Driver.fSincLUT = NULL;
	}

	DriverClose = NULL;
	DriverMix = NULL;
	DriverSetTempo = NULL;
	DriverSetMixVolume = NULL;
	DriverFixSamples = NULL;
	DriverResetMixer = NULL;
	DriverPostMix = NULL;
	DriverMixSamples = NULL;
}

bool HQ_InitDriver(int32_t mixingFrequency)
{
	// 32769Hz is absolute lowest (for FreqMulVal to fit in INT32_MAX)
	mixingFrequency = CLAMP(mixingFrequency, 32769, 768000);

	FreqMulVal = (int32_t)round((double)(1ULL << (32+FREQ_MUL_EXTRA_BITS)) / mixingFrequency);

	const int32_t maxSamplesToMix = (int32_t)ceil((mixingFrequency * 2.5) / MIN_BPM) + 1;
	fMixBuffer = (float *)malloc(maxSamplesToMix * 2 * sizeof (float));
	if (fMixBuffer == NULL)
		return false;

	Driver.Flags = DF_SUPPORTS_MIDI | DF_USES_VOLRAMP | DF_HAS_RESONANCE_FILTER | DF_SUPPORTS_MPT_EXT_FILTER_RANGE;
	Driver.NumChannels = 256;
	Driver.MixFrequency = mixingFrequency;
	Driver.Type = DRIVER_HQ;

	// calculate samples-per-tick tables
	const double dMixFreq25 = Driver.MixFrequency * 2.5;
	for (int32_t bpm = MIN_BPM; bpm <= MAX_BPM; bpm++)
	{
		const double dSamplesPerTick = dMixFreq25 / bpm;
		const uint64_t samplesPerTickFp = (uint64_t)((dSamplesPerTick * BPM_FRAC_SCALE) + 0.5); // rounded

		const uint32_t i = bpm - MIN_BPM;
		SamplesPerTickInt[i] = (uint32_t)(samplesPerTickFp >> BPM_FRAC_BITS);
		SamplesPerTickFrac[i] = (uint32_t)(samplesPerTickFp & BPM_FRAC_MASK);
	}

	// setup driver functions
	DriverClose = HQ_CloseDriver;
	DriverMix = HQ_Mix;
	DriverSetTempo = HQ_SetTempo;
	DriverSetMixVolume = HQ_SetMixVolume;
	DriverFixSamples = NULL; // not used, we do it in realtime instead for accuracy
	DriverResetMixer = HQ_ResetMixer;
	DriverPostMix = HQ_PostMix;
	DriverMixSamples = HQ_MixSamples;

	return CreateWindowedSincKernel();
}
