/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Profile table of the PHY. The profiles are numbered by bandwidth and
 * then by bit rate: 1 to 6 are in the class 25k, 7 to 13 in the class
 * 110k. The name of a class is the nominal channel width that it fits
 * into: 25k a 25 kHz channel (about 22 kHz occupied), 110k about 110 kHz
 * occupied. A class of 12.5 kHz would be 12k5.
 * Profile 1, the control and default profile, stays first. The ids of the
 * linear profiles of one sample rate rise with the bit rate (2 to 6 and 7
 * to 13). The 8-bit profile id is sent in the PHY header of each burst,
 * and the MAC names the profiles of a station in 16 bits, so the largest
 * id is 15. Id 0 is not a profile on air (in fart_phy_config it selects
 * the default).
 */
#include "fart/phy.h"

/* Profile table. occupied_bw_hz: 99 % bandwidth from `fart-phytest profiles`
 * (Welch PSD of a long random burst). A unit test checks it. The profiles
 * are band-independent parameter sets. The mapping to a band plan
 * (channel, allowed bandwidth) is outside the PHY.
 *
 * fec is the rate of the payload code: the convolutional code of that
 * rate, or the LDPC code of the same rate (pfec.h). code is the payload
 * code that a PHY of the profile sends by default (fart_phy_set_code()
 * changes it; the PHY header of each burst names its code). Every
 * profile uses the LDPC code: on the linear profiles of the LinHT units it
 * is 1.5 to 2.2 dB better than the convolutional code at the same goodput,
 * and on profile 1 1.4 to 2.1 dB at 1 % frame loss for frames of 100 to
 * 1200 bytes in simulation, for more CPU time in the receiver. Only for
 * the shortest frames (a 14 byte ACK) the convolutional code is 0.2 to
 * 0.3 dB better. A name gives the modulation, the class and the rate of
 * the code (r34 = 3/4), not the code itself. */
static const struct fart_phy_profile profiles[] = {
    /* FART burst format with the coherent receiver (cgmsk.c). m is the
     * length of the Gaussian pulse in symbols. Class 25k: 20.8 kBd in a
     * 25 kHz channel. Profile 1 is the control and default profile. */
    { 1, "gmsk-25k-r34",  62500, 3, 3, 0.5f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 21484.0,
      FART_PHY_FRAMING_GMSK },
    /* Linear modulations with a root raised cosine pulse (lphy.c). k is
     * the number of samples per symbol, rounded down; m is the half
     * length of the pulse in symbols and bt its roll-off. The other
     * parameters are in fart_phy_linear_profile_get().
     * class 25k: 20.8 kBd in a 25 kHz channel, roll-off 0.2. 64-QAM and
     * 256-QAM are for a link with a high SNR: the transmitter and the
     * receiver of the SX1255 leave an EVM of about -36 dB at 20.8 kBd */
    { 2, "qpsk-25k-r34",   62500, 3, 8, 0.2f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 22330.0,
      FART_PHY_FRAMING_LINEAR },
    { 3, "qam16-25k-r12",  62500, 3, 8, 0.2f,
      FART_PHY_FEC_CONV_R12, FART_PHY_CODE_LDPC, 1600, 22330.0,
      FART_PHY_FRAMING_LINEAR },
    { 4, "qam16-25k-r34",  62500, 3, 8, 0.2f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 22330.0,
      FART_PHY_FRAMING_LINEAR },
    { 5, "qam64-25k-r34",  62500, 3, 8, 0.2f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 22330.0,
      FART_PHY_FRAMING_LINEAR },
    { 6, "qam256-25k-r34", 62500, 3, 8, 0.2f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 22330.0,
      FART_PHY_FRAMING_LINEAR },
    /* class 110k: 100 kBd, roll-off 0.25. Rate 5/6 is a rate of the LDPC code
     * alone. */
    { 7, "qpsk-110k-r12",  250000, 2, 8, 0.25f,
      FART_PHY_FEC_CONV_R12, FART_PHY_CODE_LDPC, 1600, 110290.0,
      FART_PHY_FRAMING_LINEAR },
    { 8, "qpsk-110k-r34",  250000, 2, 8, 0.25f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 110290.0,
      FART_PHY_FRAMING_LINEAR },
    { 9, "qam16-110k-r12",  250000, 2, 8, 0.25f,
      FART_PHY_FEC_CONV_R12, FART_PHY_CODE_LDPC, 1600, 110290.0,
      FART_PHY_FRAMING_LINEAR },
    { 10, "qam16-110k-r34", 250000, 2, 8, 0.25f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 110290.0,
      FART_PHY_FRAMING_LINEAR },
    { 11, "qam64-110k-r34", 250000, 2, 8, 0.25f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 110290.0,
      FART_PHY_FRAMING_LINEAR },
    { 12, "qam64-110k-r56", 250000, 2, 8, 0.25f,
      FART_PHY_FEC_LDPC_R56, FART_PHY_CODE_LDPC, 1600, 110290.0,
      FART_PHY_FRAMING_LINEAR },
    { 13, "qam256-110k-r34", 250000, 2, 8, 0.25f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 110290.0,
      FART_PHY_FRAMING_LINEAR },
    /* class 350k (experimental): 333.3 kBd at 500 kS/s, 1.5 samples per
     * symbol, roll-off 0.2, 2 Mbit/s raw with 64-QAM. */
    { 14, "qam64-350k-r34", 500000, 1, 8, 0.2f,
      FART_PHY_FEC_CONV_R34, FART_PHY_CODE_LDPC, 1600, 356689.0,
      FART_PHY_FRAMING_LINEAR },
    { 15, "qam64-350k-r56", 500000, 1, 8, 0.2f,
      FART_PHY_FEC_LDPC_R56, FART_PHY_CODE_LDPC, 1600, 356689.0,
      FART_PHY_FRAMING_LINEAR },
};
#define NPROFILES (sizeof(profiles) / sizeof(profiles[0]))

unsigned fart_phy_profile_count(void)
{
    return profiles[NPROFILES - 1].id;
}

const char *fart_phy_fec_name(int fec)
{
    switch (fec) {
    case FART_PHY_FEC_CONV_R12: return "v27";
    case FART_PHY_FEC_CONV_R34: return "v27p34";
    default:                    return "unknown";
    }
}

const struct fart_phy_profile *fart_phy_profile_get(uint32_t id)
{
    if (id == 0)
        id = FART_PHY_DEFAULT_PROFILE;
    for (size_t i = 0; i < NPROFILES; i++)
        if (profiles[i].id == id)
            return &profiles[i];
    return NULL;
}

/* Parameters of the linear profiles that the profile table does not
 * hold. tx_rms: see fart-phytest papr. */
static const struct fart_phy_linear_profile lin_profiles[] = {
    /* id  Rs      sps16 bits rms    pilots */
    { 2,  20833,  48,  2,   0.53f,  16 },
    { 3,  20833,  48,  4,   0.41f,  16 },
    { 4,  20833,  48,  4,   0.41f,  16 },
    { 5,  20833,  48,  6,   0.39f,  16 },
    { 6,  20833,  48,  8,   0.38f,  16 },
    { 7,  100000, 40,  2,   0.55f,  16 },
    { 8,  100000, 40,  2,   0.55f,  16 },
    { 9,  100000, 40,  4,   0.42f,  16 },
    { 10, 100000, 40,  4,   0.42f,  16 },
    { 11, 100000, 40,  6,   0.40f,  16 },
    { 12, 100000, 40,  6,   0.40f,  16 },
    { 13, 100000, 40,  8,   0.39f,  16 },
    { 14, 333333, 24,  6,   0.39f,  16 },
    { 15, 333333, 24,  6,   0.39f,  16 },
};
#define NLIN (sizeof(lin_profiles) / sizeof(lin_profiles[0]))

const struct fart_phy_linear_profile *fart_phy_linear_profile_get(uint32_t id)
{
    for (size_t i = 0; i < NLIN; i++)
        if (lin_profiles[i].id == id)
            return &lin_profiles[i];
    return NULL;
}

float fart_phy_profile_symbol_energy(uint32_t id)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    if (!pr)
        return 0.0f;
    const struct fart_phy_linear_profile *lin =
        fart_phy_linear_profile_get(pr->id);
    if (pr->framing != FART_PHY_FRAMING_LINEAR || !lin)
        return (float)pr->k;
    return (float)lin->sps16 / 16.0f * lin->tx_rms * lin->tx_rms;
}
