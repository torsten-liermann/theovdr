/* SPDX-License-Identifier: GPL-2.0-only
 * Live DVB-C channel scanner & per-tuner reception probe using standard VDR 2.8.4
 * cDevice / cFilter / libsi interfaces (works natively with mcli without /dev/dvb).
 */
#include "dvbc_scanner.h"

#include <libsi/descriptor.h>
#include <libsi/section.h>
#include <linux/dvb/frontend.h>
#include <vdr/channels.h>
#include <vdr/config.h>
#include <vdr/device.h>
#include <vdr/dvbdevice.h>
#include <vdr/filter.h>
#include <vdr/menu.h>
#include <vdr/player.h>
#include <vdr/plugin.h>
#include <vdr/sources.h>
#include <vdr/timers.h>
#include <vdr/tools.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <unistd.h>

namespace avgsetup {

namespace {

// Must match plugins/mcli/src/mcli_service.h
constexpr int kMaxMcliTuners = 16;
struct McliTunerInfo {
    int type[kMaxMcliTuners];
    char name[kMaxMcliTuners][128];
    int preference[kMaxMcliTuners];
};

static int ReadEnvInt(const char *name, int defVal, int minVal, int maxVal)
{
    const char *v = getenv(name);
    if (!v || !*v) return defVal;
    int n = atoi(v);
    if (n < minVal) return minVal;
    if (n > maxVal) return maxVal;
    return n;
}

static int64_t MonoMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

static std::string TrimString(const char *s)
{
    if (!s) return "";
    while (*s && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) s++;
    std::string out(s);
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t' || out.back() == '\r' || out.back() == '\n'))
        out.pop_back();
    return out;
}

static cChannel MakeProbeChannel(const CableTransponder &tp)
{
    cChannel ch;
    char params[32];
    snprintf(params, sizeof(params), "C0M%d", tp.qam);
    ch.SetTransponderData(cSource::FromString("C"), tp.freqKhz, tp.srate, params, true);
    // Keep Name and Provider empty so mcli recognizes is_scan=true!
    ch.SetName("", "", "");
    return ch;
}

static std::string FormatSatVdrParams(const TransponderSeed &ts)
{
    char pol = (ts.polarisation == 'V' || ts.polarisation == 'v') ? 'V' : 'H';
    bool isS2 = (ts.system == "DVB-S2");
    int modCode = 2; // QPSK
    if (ts.modulation == "8PSK") modCode = 5;
    else if (ts.modulation == "16APSK") modCode = 10;
    else if (ts.modulation == "32APSK") modCode = 11;

    std::string fecCode = "0"; // AUTO
    if (ts.fec == "1/2") fecCode = "12";
    else if (ts.fec == "2/3") fecCode = "23";
    else if (ts.fec == "3/4") fecCode = "34";
    else if (ts.fec == "4/5") fecCode = "45";
    else if (ts.fec == "5/6") fecCode = "56";
    else if (ts.fec == "7/8") fecCode = "78";
    else if (ts.fec == "8/9") fecCode = "89";
    else if (ts.fec == "9/10") fecCode = "910";
    else if (ts.fec == "3/5") fecCode = "35";

    char buf[48];
    if (isS2) {
        snprintf(buf, sizeof(buf), "%cC%sM%dO35S1", pol, fecCode.c_str(), modCode);
    } else {
        snprintf(buf, sizeof(buf), "%cC%sM%dS0", pol, fecCode.c_str(), modCode);
    }
    return buf;
}

static cChannel MakeSatProbeChannel(int source, const TransponderSeed &ts)
{
    cChannel ch;
    std::string params = FormatSatVdrParams(ts);
    int freqMhz = ts.freqKhz / 1000;
    ch.SetTransponderData(source, freqMhz, ts.srate, params.c_str(), true);
    ch.SetName("", "", "");
    return ch;
}

static std::vector<cDevice *> FindSatDevices(int source)
{
    std::vector<cDevice *> out;
    for (int i = 0; i < cDevice::NumDevices(); i++) {
        cDevice *dev = cDevice::GetDevice(i);
        if (!dev) continue;
        if (dev->IsPrimaryDevice() && !dev->ProvidesSource(source)) continue;
        if (dev->ProvidesSource(source)) {
            out.push_back(dev);
        }
    }
    return out;
}

static const char *FeTypeLabel(int feType)
{
    switch (feType) {
        case FE_QAM:  return "DVB-C";
        case FE_QPSK: return "DVB-S";
        case FE_OFDM: return "DVB-T";
        case FE_ATSC: return "ATSC";
        case 4:       return "DVB-S2";
        default:      return "DVB";
    }
}

static bool HasActiveRecordingTimer()
{
    if (cRecordControls::Active()) return true;
    LOCK_TIMERS_READ;
    for (const cTimer *t = Timers->First(); t; t = Timers->Next(t)) {
        if (t->Recording()) return true;
    }
    return false;
}

static std::vector<cDevice *> FindCableDevices()
{
    std::vector<cDevice *> out;
    int cableSrc = cSource::FromString("C");
    for (int i = 0; i < cDevice::NumDevices(); i++) {
        cDevice *dev = cDevice::GetDevice(i);
        if (!dev) continue;
        if (dev->IsPrimaryDevice() && !dev->ProvidesSource(cableSrc)) continue;
        if (dev->ProvidesSource(cableSrc)) {
            out.push_back(dev);
        }
    }
    return out;
}

// Live DVB-SI section collector attached to a cDevice via standard VDR cFilter.
class cDvbcScanFilter : public cFilter {
public:
    explicit cDvbcScanFilter(bool wantNit, int expectedNetworkId = 0)
        : wantNit_(wantNit), expectedNetworkId_(expectedNetworkId)
    {
        Set(0x00, 0x00, 0xFF); // PAT
        Set(0x11, 0x42, 0xFF); // SDT actual
        if (wantNit_) {
            Set(0x10, 0x40, 0xFF); // NIT actual
            if (expectedNetworkId_ > 0) {
                Set(0x10, 0x41, 0xFF); // NIT other (for matching operator network_id)
            }
        }
    }

    struct SdtServiceInfo {
        int serviceType = 1;
        bool freeCaMode = false;
        std::string name;
        std::string provider;
    };

    struct PmtServiceInfo {
        bool received = false;
        int vpid = 0;
        int ppid = 0;
        int vtype = 0;
        int tpid = 0;
        int numApids = 0;
        int apids[MAXAPIDS + 1] = {0};
        int atypes[MAXAPIDS + 1] = {0};
        char alangs[MAXAPIDS][MAXLANGCODE2] = {{0}};
        int numDpids = 0;
        int dpids[MAXDPIDS + 1] = {0};
        int dtypes[MAXDPIDS + 1] = {0};
        char dlangs[MAXDPIDS][MAXLANGCODE2] = {{0}};
        int numSpids = 0;
        int spids[MAXSPIDS + 1] = {0};
        char slangs[MAXSPIDS][MAXLANGCODE2] = {{0}};
        uchar subtitlingTypes[MAXSPIDS] = {0};
        uint16_t compositionPageIds[MAXSPIDS] = {0};
        uint16_t ancillaryPageIds[MAXSPIDS] = {0};
        int numCaids = 0;
        int caids[MAXCAIDS + 1] = {0};

        void AddCaId(int caid)
        {
            if (caid <= 0 || numCaids >= MAXCAIDS) return;
            for (int i = 0; i < numCaids; i++) {
                if (caids[i] == caid) return;
            }
            caids[numCaids++] = caid;
            caids[numCaids] = 0;
        }
    };

    struct CollectedData {
        bool patDone = false;
        bool sdtDone = false;
        bool nitDone = false;
        bool allPmtsDone = false;
        int tsid = 0;
        int onid = 0;
        int networkId = 0;
        std::string networkName;
        std::vector<CableTransponder> nitTransponders;
        std::vector<TransponderSeed> satNitTransponders;
        std::map<int, int> sidToPmtPid;
        std::map<int, SdtServiceInfo> sdtServices;
        std::map<int, PmtServiceInfo> pmtServices;
    };

    CollectedData Snapshot() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        CollectedData d;
        d.patDone = patDone_;
        d.sdtDone = sdtDone_;
        const NitBucket &nb = (!nitActual_.cable.empty() || !nitActual_.sat.empty() || nitActual_.done)
                                  ? nitActual_
                                  : nitOther_;
        d.nitDone = nb.done;
        d.tsid = tsid_;
        d.onid = onid_;
        d.networkId = nb.nid;
        d.networkName = nb.name;
        d.nitTransponders = nb.cable;
        d.satNitTransponders = nb.sat;
        d.sidToPmtPid = sidToPmtPid_;
        d.sdtServices = sdtServices_;
        d.pmtServices = pmtServices_;
        if (patDone_) {
            bool all = true;
            for (const auto &kv : sidToPmtPid_) {
                auto it = pmtServices_.find(kv.first);
                if (it == pmtServices_.end() || !it->second.received) {
                    all = false;
                    break;
                }
            }
            d.allPmtsDone = all;
        }
        return d;
    }

protected:
    void Process(u_short Pid, u_char Tid, const u_char *Data, int Length) override
    {
        if (!Data || Length < 8) return;

        if (Pid == 0x00 && Tid == 0x00) {
            SI::PAT pat(Data, false);
            if (!pat.CheckCRCAndParse()) return;
            std::vector<int> newPmtPids;
            {
                std::lock_guard<std::mutex> lk(mu_);
                int ver = pat.getVersionNumber();
                int sec = pat.getSectionNumber();
                int last = pat.getLastSectionNumber();
                if (patVersion_ != ver) {
                    patVersion_ = ver;
                    patSections_.clear();
                    sidToPmtPid_.clear();
                }
                tsid_ = pat.getTransportStreamId();
                patSections_.insert(sec);
                SI::PAT::Association assoc;
                for (SI::Loop::Iterator it; pat.associationLoop.getNext(assoc, it); ) {
                    if (assoc.isNITPid()) continue;
                    int sid = assoc.getServiceId();
                    int pmtPid = assoc.getPid();
                    if (sid > 0 && pmtPid >= 32 && pmtPid < 8191) {
                        sidToPmtPid_[sid] = pmtPid;
                        if (subscribedPmtPids_.insert(pmtPid).second) {
                            newPmtPids.push_back(pmtPid);
                        }
                    }
                }
                if (static_cast<int>(patSections_.size()) > last) {
                    patDone_ = true;
                }
            }
            for (int p : newPmtPids) {
                Add(static_cast<u_short>(p), 0x02, 0xFF);
            }
            return;
        }

        if (Pid == 0x11 && Tid == 0x42) {
            SI::SDT sdt(Data, false);
            if (!sdt.CheckCRCAndParse()) return;
            std::lock_guard<std::mutex> lk(mu_);
            int ver = sdt.getVersionNumber();
            int sec = sdt.getSectionNumber();
            int last = sdt.getLastSectionNumber();
            if (sdtVersion_ != ver) {
                sdtVersion_ = ver;
                sdtSections_.clear();
                sdtServices_.clear();
            }
            onid_ = sdt.getOriginalNetworkId();
            if (tsid_ == 0) tsid_ = sdt.getTransportStreamId();
            sdtSections_.insert(sec);

            SI::SDT::Service srv;
            for (SI::Loop::Iterator it; sdt.serviceLoop.getNext(srv, it); ) {
                int sid = srv.getServiceId();
                if (sid <= 0) continue;
                SdtServiceInfo info;
                info.freeCaMode = (srv.getFreeCaMode() != 0);
                SI::Descriptor *d = nullptr;
                for (SI::Loop::Iterator it2; (d = srv.serviceDescriptors.getNext(it2)); ) {
                    if (d->getDescriptorTag() == SI::ServiceDescriptorTag) {
                        auto *sd = static_cast<SI::ServiceDescriptor *>(d);
                        info.serviceType = sd->getServiceType();
                        char nbuf[Utf8BufSize(256)] = {0};
                        char pbuf[Utf8BufSize(256)] = {0};
                        sd->serviceName.getText(nbuf, sizeof(nbuf));
                        sd->providerName.getText(pbuf, sizeof(pbuf));
                        info.name = TrimString(nbuf);
                        info.provider = TrimString(pbuf);
                    }
                    delete d;
                }
                sdtServices_[sid] = std::move(info);
            }
            if (static_cast<int>(sdtSections_.size()) > last) {
                sdtDone_ = true;
            }
            return;
        }

        if (Pid == 0x10 && (Tid == 0x40 || Tid == 0x41) && wantNit_) {
            SI::NIT nit(Data, false);
            if (!nit.CheckCRCAndParse()) return;
            std::lock_guard<std::mutex> lk(mu_);
            int nid = nit.getNetworkId();
            // Keep NIT actual (0x40) and NIT other (0x41) in separate buckets so
            // interleaved regional/other NIT tables never reset NIT actual mid-collection.
            if (Tid == 0x41 && (expectedNetworkId_ <= 0 || nid != expectedNetworkId_)) {
                return;
            }
            NitBucket &nb = (Tid == 0x40) ? nitActual_ : nitOther_;
            int ver = nit.getVersionNumber();
            int sec = nit.getSectionNumber();
            int last = nit.getLastSectionNumber();
            if (nb.version != ver || nb.nid != nid) {
                nb.version = ver;
                nb.nid = nid;
                nb.done = false;
                nb.sections.clear();
                nb.cable.clear();
                nb.sat.clear();
                nb.name.clear();
            }
            nb.sections.insert(sec);

            SI::Descriptor *d = nullptr;
            for (SI::Loop::Iterator it; (d = nit.commonDescriptors.getNext(it)); ) {
                if (d->getDescriptorTag() == SI::NetworkNameDescriptorTag) {
                    auto *nnd = static_cast<SI::NetworkNameDescriptor *>(d);
                    char nbuf[Utf8BufSize(256)] = {0};
                    nnd->name.getText(nbuf, sizeof(nbuf));
                    std::string nn = TrimString(nbuf);
                    if (!nn.empty()) nb.name = nn;
                }
                delete d;
            }

            SI::NIT::TransportStream ts;
            for (SI::Loop::Iterator it; nit.transportStreamLoop.getNext(ts, it); ) {
                for (SI::Loop::Iterator it2; (d = ts.transportStreamDescriptors.getNext(it2)); ) {
                    if (d->getDescriptorTag() == SI::CableDeliverySystemDescriptorTag) {
                        auto *cd = static_cast<SI::CableDeliverySystemDescriptor *>(d);
                        int freqKhz = static_cast<int>(std::lround(BCD2INT(cd->getFrequency()) / 10.0));
                        int srate = BCD2INT(cd->getSymbolRate()) / 10;
                        int modCode = cd->getModulation();
                        int qam = 256;
                        switch (modCode) {
                            case 1: qam = 16; break;
                            case 2: qam = 32; break;
                            case 3: qam = 64; break;
                            case 4: qam = 128; break;
                            case 5: qam = 256; break;
                            default: qam = 256; break;
                        }
                        if (freqKhz >= 47000 && freqKhz <= 1002000 && srate >= 1000 && srate <= 7200) {
                            CableTransponder tp{freqKhz, qam, srate};
                            if (std::find(nb.cable.begin(), nb.cable.end(), tp) == nb.cable.end()) {
                                nb.cable.push_back(tp);
                            }
                        }
                    } else if (d->getDescriptorTag() == SI::SatelliteDeliverySystemDescriptorTag) {
                        auto *sd = static_cast<SI::SatelliteDeliverySystemDescriptor *>(d);
                        // DVB EN 300 468: frequency in 10 kHz BCD -> kHz = BCD * 10
                        int freqKhz = BCD2INT(sd->getFrequency()) * 10;
                        int srate = BCD2INT(sd->getSymbolRate()) / 10;
                        int polCode = sd->getPolarization();
                        if ((polCode == 0 || polCode == 1) &&
                            freqKhz >= 10700000 && freqKhz <= 12750000 &&
                            srate >= 1000 && srate <= 45000) {
                            TransponderSeed st;
                            st.freqKhz = freqKhz;
                            st.srate = srate;
                            st.polarisation = (polCode == 1) ? 'V' : 'H';
                            st.system = sd->getModulationSystem() ? "DVB-S2" : "DVB-S";
                            int mt = sd->getModulationType();
                            st.modulation = (mt == 2) ? "8PSK" : "QPSK";
                            switch (sd->getFecInner()) {
                                case 1: st.fec = "1/2"; break;
                                case 2: st.fec = "2/3"; break;
                                case 3: st.fec = "3/4"; break;
                                case 4: st.fec = "5/6"; break;
                                case 5: st.fec = "7/8"; break;
                                case 6: st.fec = "8/9"; break;
                                case 7: st.fec = "3/5"; break;
                                case 8: st.fec = "4/5"; break;
                                case 9: st.fec = "9/10"; break;
                                default: st.fec = "AUTO"; break;
                            }
                            bool dup = false;
                            for (const auto &ex : nb.sat) {
                                if (std::abs(ex.freqKhz - st.freqKhz) <= 2000 &&
                                    ex.polarisation == st.polarisation &&
                                    std::abs(ex.srate - st.srate) <= 20) {
                                    dup = true;
                                    break;
                                }
                            }
                            if (!dup) nb.sat.push_back(std::move(st));
                        }
                    }
                    delete d;
                }
            }
            if (static_cast<int>(nb.sections.size()) > last) {
                nb.done = true;
            }
            return;
        }

        if (Tid == 0x02) {
            SI::PMT pmt(Data, false);
            if (!pmt.CheckCRCAndParse()) return;
            std::lock_guard<std::mutex> lk(mu_);
            int sid = pmt.getServiceId();
            if (sid <= 0) return;

            PmtServiceInfo info;
            info.received = true;
            info.ppid = pmt.getPCRPid();

            SI::Descriptor *d = nullptr;
            for (SI::Loop::Iterator it; (d = pmt.commonDescriptors.getNext(it)); ) {
                if (d->getDescriptorTag() == SI::CaDescriptorTag) {
                    auto *ca = static_cast<SI::CaDescriptor *>(d);
                    info.AddCaId(ca->getCaType());
                }
                delete d;
            }

            SI::PMT::Stream stream;
            for (SI::Loop::Iterator it; pmt.streamLoop.getNext(stream, it); ) {
                int esPid = stream.getPid();
                int st = stream.getStreamType();
                if (esPid < 32 || esPid >= 8191) continue;

                // Collect CA descriptors on elementary streams too
                for (SI::Loop::Iterator it2; (d = stream.streamDescriptors.getNext(it2)); ) {
                    if (d->getDescriptorTag() == SI::CaDescriptorTag) {
                        auto *ca = static_cast<SI::CaDescriptor *>(d);
                        info.AddCaId(ca->getCaType());
                    }
                    delete d;
                }

                switch (st) {
                    case 0x01:
                    case 0x02:
                    case 0x1B:
                    case 0x24:
                        if (info.vpid == 0) {
                            info.vpid = esPid;
                            info.vtype = st;
                        }
                        break;
                    case 0x03:
                    case 0x04:
                    case 0x0F:
                    case 0x11:
                        if (info.numApids < MAXAPIDS) {
                            info.apids[info.numApids] = esPid;
                            info.atypes[info.numApids] = st;
                            strn0cpy(info.alangs[info.numApids], "deu", MAXLANGCODE2);
                            for (SI::Loop::Iterator it2; (d = stream.streamDescriptors.getNext(it2)); ) {
                                if (d->getDescriptorTag() == SI::ISO639LanguageDescriptorTag) {
                                    auto *ld = static_cast<SI::ISO639LanguageDescriptor *>(d);
                                    SI::ISO639LanguageDescriptor::Language l;
                                    SI::Loop::Iterator lit;
                                    if (ld->languageLoop.getNext(l, lit)) {
                                        char code[4] = {l.languageCode[0], l.languageCode[1], l.languageCode[2], 0};
                                        if (code[0]) strn0cpy(info.alangs[info.numApids], code, MAXLANGCODE2);
                                    }
                                }
                                delete d;
                            }
                            info.numApids++;
                            info.apids[info.numApids] = 0;
                        }
                        break;
                    case 0x06: {
                        bool isAc3 = false;
                        int dType = 0x6A;
                        char lang[MAXLANGCODE2] = "deu";
                        for (SI::Loop::Iterator it2; (d = stream.streamDescriptors.getNext(it2)); ) {
                            switch (d->getDescriptorTag()) {
                                case SI::AC3DescriptorTag:
                                    isAc3 = true;
                                    dType = SI::AC3DescriptorTag;
                                    break;
                                case SI::EnhancedAC3DescriptorTag:
                                    isAc3 = true;
                                    dType = SI::EnhancedAC3DescriptorTag;
                                    break;
                                case SI::ISO639LanguageDescriptorTag: {
                                    auto *ld = static_cast<SI::ISO639LanguageDescriptor *>(d);
                                    SI::ISO639LanguageDescriptor::Language l;
                                    SI::Loop::Iterator lit;
                                    if (ld->languageLoop.getNext(l, lit)) {
                                        char code[4] = {l.languageCode[0], l.languageCode[1], l.languageCode[2], 0};
                                        if (code[0]) strn0cpy(lang, code, MAXLANGCODE2);
                                    }
                                    break;
                                }
                                case SI::TeletextDescriptorTag:
                                    if (info.tpid == 0) info.tpid = esPid;
                                    break;
                                case SI::SubtitlingDescriptorTag: {
                                    auto *sub = static_cast<SI::SubtitlingDescriptor *>(d);
                                    SI::SubtitlingDescriptor::Subtitling s;
                                    for (SI::Loop::Iterator sit; sub->subtitlingLoop.getNext(s, sit); ) {
                                        if (info.numSpids < MAXSPIDS) {
                                            info.spids[info.numSpids] = esPid;
                                            char code[4] = {s.languageCode[0], s.languageCode[1], s.languageCode[2], 0};
                                            strn0cpy(info.slangs[info.numSpids], code[0] ? code : "deu", MAXLANGCODE2);
                                            info.subtitlingTypes[info.numSpids] = static_cast<uchar>(s.getSubtitlingType());
                                            info.compositionPageIds[info.numSpids] = static_cast<uint16_t>(s.getCompositionPageId());
                                            info.ancillaryPageIds[info.numSpids] = static_cast<uint16_t>(s.getAncillaryPageId());
                                            info.numSpids++;
                                            info.spids[info.numSpids] = 0;
                                        }
                                    }
                                    break;
                                }
                                default:
                                    break;
                            }
                            delete d;
                        }
                        if (isAc3 && info.numDpids < MAXDPIDS) {
                            info.dpids[info.numDpids] = esPid;
                            info.dtypes[info.numDpids] = dType;
                            strn0cpy(info.dlangs[info.numDpids], lang, MAXLANGCODE2);
                            info.numDpids++;
                            info.dpids[info.numDpids] = 0;
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
            pmtServices_[sid] = info;
        }
    }

private:
    struct NitBucket {
        int version = -1;
        int nid = 0;
        bool done = false;
        std::set<int> sections;
        std::string name;
        std::vector<CableTransponder> cable;
        std::vector<TransponderSeed> sat;
    };

    bool wantNit_ = true;
    int expectedNetworkId_ = 0;
    mutable std::mutex mu_;
    int patVersion_ = -1;
    int sdtVersion_ = -1;
    std::set<int> patSections_;
    std::set<int> sdtSections_;
    std::set<int> subscribedPmtPids_;
    bool patDone_ = false;
    bool sdtDone_ = false;
    int tsid_ = 0;
    int onid_ = 0;
    NitBucket nitActual_;
    NitBucket nitOther_;
    std::map<int, int> sidToPmtPid_;
    std::map<int, SdtServiceInfo> sdtServices_;
    std::map<int, PmtServiceInfo> pmtServices_;
};

} // namespace

std::vector<CableTransponder> BuildDefaultCableGrid()
{
    std::vector<CableTransponder> grid;
    std::set<std::tuple<int, int, int>> seen;
    auto push = [&](int freqKhz, int qam, int srate) {
        if (seen.emplace(freqKhz, qam, srate).second) {
            grid.push_back(CableTransponder{freqKhz, qam, srate});
        }
    };

    // 1. Common German cable NIT home / main frequencies first (Vodafone, PYUR, regional)
    static constexpr int kSeedMhz[] = {
        114, 122, 330, 338, 346, 354, 362, 370, 378, 386,
        394, 402, 410, 418, 426, 434, 442, 450, 458, 466, 474
    };
    for (int mhz : kSeedMhz) push(mhz * 1000, 256, 6900);
    for (int mhz : kSeedMhz) push(mhz * 1000, 64, 6900);

    // 2. Complete standard European 8 MHz DVB-C grid (114..858 MHz, plus legacy 113/121 MHz)
    push(113000, 64, 6900);
    push(121000, 64, 6900);
    push(113000, 256, 6900);
    push(121000, 256, 6900);
    for (int mhz = 114; mhz <= 858; mhz += 8) {
        push(mhz * 1000, 256, 6900);
    }
    for (int mhz = 114; mhz <= 858; mhz += 8) {
        push(mhz * 1000, 64, 6900);
    }
    // 3. Regional 6875 kSym/s fallback on common carriers
    for (int mhz : kSeedMhz) {
        push(mhz * 1000, 256, 6875);
        push(mhz * 1000, 64, 6875);
    }
    return grid;
}

std::vector<CableTransponder> BuildProviderCableGrid(const ScanConfig &cfg)
{
    std::vector<CableTransponder> grid;
    std::set<std::tuple<int, int, int>> seen;
    auto push = [&](const CableTransponder &tp) {
        if (tp.freqKhz >= 47000 && tp.freqKhz <= 1002000 && tp.srate >= 1000 && tp.srate <= 7200) {
            if (seen.emplace(tp.freqKhz, tp.qam, tp.srate).second) {
                grid.push_back(tp);
            }
        }
    };
    for (const auto &tp : cfg.startTransponders) {
        push(tp);
    }
    for (const auto &tp : BuildDefaultCableGrid()) {
        push(tp);
    }
    return grid;
}

// --- DvbcTunerProber -------------------------------------------------------

DvbcTunerProber::DvbcTunerProber() : cThread("avgsetup-tunerprobe") {}

DvbcTunerProber::~DvbcTunerProber()
{
    StopProbe();
}

void DvbcTunerProber::StartProbe()
{
    StopProbe();
    cancel_.store(false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap_ = TunerProbeSnapshot{};
        snap_.running = true;
        snap_.summary = "Prüfe Empfang je Tuner...";
    }
    Start();
}

void DvbcTunerProber::StopProbe()
{
    cancel_.store(true);
    Cancel(3);
}

TunerProbeSnapshot DvbcTunerProber::Snapshot() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return snap_;
}

void DvbcTunerProber::Action()
{
    int lockMs = ReadEnvInt("AVGSETUP_PROBE_LOCK_MS", 1800, 150, 5000);
    std::vector<TunerProbeEntry> entries;

    // 1. Dynamically discover ALL physical tuners (DVB-C, DVB-S, DVB-S2) via mcli GetTunerInfo!
    int cableCount = 0;
    int satCount = 0;
    cPlugin *mcli = cPluginManager::GetPlugin("mcli");
    if (mcli) {
        McliTunerInfo info;
        memset(&info, 0, sizeof(info));
        for (int i = 0; i < kMaxMcliTuners; i++) info.preference[i] = -1;
        if (mcli->Service("GetTunerInfo", &info)) {
            int idx = 0;
            for (int i = 0; i < kMaxMcliTuners; i++) {
                if (info.preference[i] == -1 || info.name[i][0] == '\0') break;
                if (info.type[i] == FE_QAM || info.type[i] == FE_QPSK || info.type[i] == 4) {
                    idx++;
                    if (info.type[i] == FE_QAM) cableCount++;
                    else satCount++;
                    TunerProbeEntry e;
                    e.index = idx;
                    e.name = info.name[i];
                    e.type = FeTypeLabel(info.type[i]);
                    e.statusText = "Wird geprüft...";
                    entries.push_back(std::move(e));
                }
            }
        }
    }

    auto devs = FindCableDevices();
    auto satDevs = FindSatDevices(cSource::FromString("S19.2E"));
    if (entries.empty()) {
        for (size_t i = 0; i < devs.size(); i++) {
            cableCount++;
            TunerProbeEntry e;
            e.index = static_cast<int>(entries.size() + 1);
            e.name = *devs[i]->DeviceName();
            if (e.name.empty()) e.name = "DVB-C Tuner";
            e.type = "DVB-C";
            e.statusText = "Wird geprüft...";
            entries.push_back(std::move(e));
        }
        for (size_t i = 0; i < satDevs.size(); i++) {
            satCount++;
            TunerProbeEntry e;
            e.index = static_cast<int>(entries.size() + 1);
            e.name = *satDevs[i]->DeviceName();
            if (e.name.empty()) e.name = "DVB-S2 Tuner";
            e.type = "DVB-S2";
            e.statusText = "Wird geprüft...";
            entries.push_back(std::move(e));
        }
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        snap_.totalCableTuners = cableCount;
        snap_.totalSatTuners = satCount;
        snap_.tuners = entries;
        if (entries.empty()) {
            snap_.running = false;
            snap_.done = true;
            snap_.summary = "Kein DVB-Tuner gefunden (NetCeiver prüfen)";
            return;
        }
    }

    // 2. Build short probe carrier list for cable: existing cable channels first, then common German seeds
    std::vector<CableTransponder> probeCarriers;
    if (cableCount > 0) {
        {
            LOCK_CHANNELS_READ;
            for (const cChannel *ch = Channels->First(); ch && probeCarriers.size() < 4; ch = Channels->Next(ch)) {
                if (ch->GroupSep() || !ch->IsCable() || ch->Frequency() <= 0) continue;
                cDvbTransponderParameters dtp(ch->Parameters());
                int qam = (dtp.Modulation() == QAM_64) ? 64 : 256;
                CableTransponder tp{ch->Frequency(), qam, ch->Srate() > 0 ? ch->Srate() : 6900};
                if (std::find(probeCarriers.begin(), probeCarriers.end(), tp) == probeCarriers.end())
                    probeCarriers.push_back(tp);
            }
        }
        static constexpr int kProbeSeeds[] = {
            114, 122, 330, 338, 346, 354, 362, 370, 378, 386, 394, 402, 410, 418, 426, 434, 442, 450
        };
        for (int mhz : kProbeSeeds) {
            CableTransponder tp{mhz * 1000, 256, 6900};
            if (std::find(probeCarriers.begin(), probeCarriers.end(), tp) == probeCarriers.end())
                probeCarriers.push_back(tp);
        }
        for (int mhz : kProbeSeeds) {
            CableTransponder tp{mhz * 1000, 64, 6900};
            if (std::find(probeCarriers.begin(), probeCarriers.end(), tp) == probeCarriers.end())
                probeCarriers.push_back(tp);
        }
    }

    // 3. Pick free devices (never disturb active recordings)
    std::vector<cDevice *> freeDevs;
    for (cDevice *d : devs) {
        if (!d->Receiving()) freeDevs.push_back(d);
    }
    std::vector<cDevice *> freeSatDevs;
    for (cDevice *d : satDevs) {
        if (!d->Receiving()) freeSatDevs.push_back(d);
    }

    int origUpdate = Setup.UpdateChannels;
    Setup.UpdateChannels = 0;

    CableTransponder lockedCarrier{};
    bool foundCarrier = false;
    if (cableCount > 0 && !freeDevs.empty()) {
        cDevice *d0 = freeDevs[0];
        d0->SetOccupied(10);
        for (const auto &tp : probeCarriers) {
            if (cancel_.load()) break;
            cChannel pch = MakeProbeChannel(tp);
            if (d0->SwitchChannel(&pch, false) && d0->HasLock(lockMs)) {
                lockedCarrier = tp;
                foundCarrier = true;
                break;
            }
        }
        d0->SetOccupied(0);
    }

    // Also find one working Sat carrier (Astra 19.2E standard transponders) if Sat tuners exist
    TransponderSeed lockedSatCarrier{};
    bool foundSatCarrier = false;
    int satProbeSource = cSource::FromString("S19.2E");
    if (satCount > 0 && !freeSatDevs.empty() && !cancel_.load()) {
        std::vector<TransponderSeed> satSeeds = {
            TransponderSeed{"DVB-S2", 11494000, 0, 22000, 'H', "8PSK", "2/3"},
            TransponderSeed{"DVB-S2", 11362000, 0, 22000, 'H', "8PSK", "2/3"},
            TransponderSeed{"DVB-S",  12188000, 0, 27500, 'H', "QPSK", "3/4"},
        };
        cDevice *s0 = freeSatDevs[0];
        s0->SetOccupied(10);
        for (const auto &sp : satSeeds) {
            if (cancel_.load()) break;
            cChannel pch = MakeSatProbeChannel(satProbeSource, sp);
            if (s0->SwitchChannel(&pch, false) && s0->HasLock(lockMs)) {
                lockedSatCarrier = sp;
                foundSatCarrier = true;
                break;
            }
        }
        s0->SetOccupied(0);
    }

    // 4. Probe EVERY detected tuner per delivery type without disturbing active live/recording tuners
    std::vector<cDevice *> heldDevs;
    size_t cableIdx = 0;
    size_t satIdx = 0;
    for (size_t i = 0; i < entries.size(); i++) {
        if (cancel_.load()) break;
        bool isSat = (entries[i].type == "DVB-S" || entries[i].type == "DVB-S2");
        if (!isSat) {
            cDevice *d = (cableIdx < devs.size()) ? devs[cableIdx++] : nullptr;
            if (!d) {
                entries[i].locked = false;
                entries[i].statusText = "Kein Signal (Antennenkabel prüfen)";
            } else if (d->Receiving()) {
                // Active live TV or recording tuner: NEVER retune, read live lock & signal directly!
                bool ok = d->HasLock(0);
                int str = d->SignalStrength();
                int qual = d->SignalQuality();
                entries[i].locked = ok;
                entries[i].strength = str;
                entries[i].quality = qual;
                if (ok) {
                    char buf[112];
                    snprintf(buf, sizeof(buf), "Empfang aktiv (Live/Aufnahme) · Stärke %d %% · Qual. %d %%",
                             std::max(0, str), std::max(0, qual));
                    entries[i].statusText = buf;
                } else {
                    entries[i].statusText = "Belegt (kein Signal)";
                }
            } else if (foundCarrier) {
                d->SetOccupied(10);
                heldDevs.push_back(d);
                cChannel pch = MakeProbeChannel(lockedCarrier);
                bool ok = d->SwitchChannel(&pch, false) && d->HasLock(lockMs);
                entries[i].locked = ok;
                entries[i].freqKhz = lockedCarrier.freqKhz;
                if (ok) {
                    entries[i].strength = d->SignalStrength();
                    entries[i].quality = d->SignalQuality();
                    char buf[96];
                    snprintf(buf, sizeof(buf), "Empfang OK · %d MHz · Stärke %d %% · Qual. %d %%",
                             lockedCarrier.freqKhz / 1000,
                             std::max(0, entries[i].strength),
                             std::max(0, entries[i].quality));
                    entries[i].statusText = buf;
                } else {
                    entries[i].statusText = "Kein Signal (Antennenkabel prüfen)";
                }
            } else if (d->HasLock(0)) {
                entries[i].locked = true;
                entries[i].strength = d->SignalStrength();
                entries[i].quality = d->SignalQuality();
                char buf[96];
                snprintf(buf, sizeof(buf), "Empfang aktiv · Stärke %d %% · Qual. %d %%",
                         std::max(0, entries[i].strength),
                         std::max(0, entries[i].quality));
                entries[i].statusText = buf;
            } else {
                entries[i].locked = false;
                entries[i].statusText = "Kein Signal (Antennenkabel prüfen)";
            }
        } else {
            cDevice *d = (satIdx < satDevs.size()) ? satDevs[satIdx++] : nullptr;
            if (!d) {
                entries[i].locked = false;
                entries[i].statusText = "Kein Sat-Signal (LNB/DiSEqC prüfen)";
            } else if (d->Receiving()) {
                bool ok = d->HasLock(0);
                int str = d->SignalStrength();
                int qual = d->SignalQuality();
                entries[i].locked = ok;
                entries[i].strength = str;
                entries[i].quality = qual;
                if (ok) {
                    char buf[112];
                    snprintf(buf, sizeof(buf), "Sat-Empfang aktiv (Live/Aufnahme) · Stärke %d %% · Qual. %d %%",
                             std::max(0, str), std::max(0, qual));
                    entries[i].statusText = buf;
                } else {
                    entries[i].statusText = "Belegt (kein Sat-Signal)";
                }
            } else if (foundSatCarrier) {
                d->SetOccupied(10);
                heldDevs.push_back(d);
                cChannel pch = MakeSatProbeChannel(satProbeSource, lockedSatCarrier);
                bool ok = d->SwitchChannel(&pch, false) && d->HasLock(lockMs);
                entries[i].locked = ok;
                entries[i].freqKhz = lockedSatCarrier.freqKhz;
                if (ok) {
                    entries[i].strength = d->SignalStrength();
                    entries[i].quality = d->SignalQuality();
                    char buf[96];
                    snprintf(buf, sizeof(buf), "Empfang OK · %d MHz %c · Stärke %d %% · Qual. %d %%",
                             lockedSatCarrier.freqKhz / 1000, lockedSatCarrier.polarisation,
                             std::max(0, entries[i].strength),
                             std::max(0, entries[i].quality));
                    entries[i].statusText = buf;
                } else {
                    entries[i].statusText = "Kein Sat-Signal (LNB/DiSEqC prüfen)";
                }
            } else if (d->HasLock(0)) {
                entries[i].locked = true;
                entries[i].strength = d->SignalStrength();
                entries[i].quality = d->SignalQuality();
                char buf[96];
                snprintf(buf, sizeof(buf), "Sat-Empfang aktiv · Stärke %d %% · Qual. %d %%",
                         std::max(0, entries[i].strength),
                         std::max(0, entries[i].quality));
                entries[i].statusText = buf;
            } else {
                entries[i].locked = false;
                entries[i].statusText = "Kein Sat-Signal (LNB/DiSEqC prüfen)";
            }
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            snap_.tuners = entries;
        }
    }

    for (cDevice *d : heldDevs) {
        d->SetOccupied(0);
    }
    Setup.UpdateChannels = origUpdate;

    int okCount = 0;
    int okCable = 0;
    int okSat = 0;
    for (const auto &e : entries) {
        if (e.locked) {
            okCount++;
            if (e.type == "DVB-S" || e.type == "DVB-S2") okSat++;
            else okCable++;
        }
    }

    std::lock_guard<std::mutex> lk(mu_);
    snap_.tuners = std::move(entries);
    snap_.lockedTuners = okCount;
    snap_.running = false;
    snap_.done = true;
    char sum[160];
    if (snap_.totalCableTuners > 0 && snap_.totalSatTuners > 0) {
        snprintf(sum, sizeof(sum), "%d von %d Tunern mit Empfang (%d/%d Kabel, %d/%d Sat)",
                 okCount, snap_.totalCableTuners + snap_.totalSatTuners,
                 okCable, snap_.totalCableTuners, okSat, snap_.totalSatTuners);
    } else if (snap_.totalSatTuners > 0) {
        if (okSat > 0 && lockedSatCarrier.freqKhz > 0) {
            snprintf(sum, sizeof(sum), "%d von %d Sat-Tunern mit Empfang (%d MHz %c)",
                     okSat, snap_.totalSatTuners, lockedSatCarrier.freqKhz / 1000, lockedSatCarrier.polarisation);
        } else if (okSat > 0) {
            snprintf(sum, sizeof(sum), "%d von %d Sat-Tunern mit Empfang",
                     okSat, snap_.totalSatTuners);
        } else {
            snprintf(sum, sizeof(sum), "0 von %d Sat-Tunern mit Signal – bitte Sat-Anlage prüfen",
                     snap_.totalSatTuners);
        }
    } else if (okCount > 0) {
        if (lockedCarrier.freqKhz > 0) {
            snprintf(sum, sizeof(sum), "%d von %d Kabel-Tunern mit Empfang (%d MHz)",
                     okCount, snap_.totalCableTuners, lockedCarrier.freqKhz / 1000);
        } else {
            snprintf(sum, sizeof(sum), "%d von %d Kabel-Tunern mit Empfang",
                     okCount, snap_.totalCableTuners);
        }
    } else {
        snprintf(sum, sizeof(sum), "0 von %d Kabel-Tunern mit Signal – bitte Antennenkabel prüfen",
                 snap_.totalCableTuners);
    }
    snap_.summary = sum;
    isyslog("avgsetup: Tuner-Pruefung abgeschlossen: %s", snap_.summary.c_str());
}

// --- DvbcScanner -----------------------------------------------------------

DvbcScanner::DvbcScanner() : cThread("avgsetup-dvbcscan")
{
    lockTimeoutMs_ = ReadEnvInt("AVGSETUP_LOCK_MS", 1800, 150, 5000);
    siTimeoutMs_ = ReadEnvInt("AVGSETUP_SI_MS", 3500, 500, 10000);
    nitWaitMs_ = ReadEnvInt("AVGSETUP_NIT_MS", 3500, 300, 8000);
}

DvbcScanner::~DvbcScanner()
{
    CancelScan();
}

bool DvbcScanner::IsRunning() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return snap_.phase == ScanPhase::Running;
}

ScanSnapshot DvbcScanner::Snapshot() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return snap_;
}

bool DvbcScanner::StartScan(const ScanConfig &cfg)
{
    CancelScan();
    cancel_.store(false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg_ = cfg;
        snap_ = ScanSnapshot{};
        snap_.phase = ScanPhase::Running;
        snap_.providerName = cfg.providerName.empty() ? "Automatisch suchen" : cfg.providerName;
        snap_.expectedNetworkId = cfg.expectedNetworkId;
    }
    Start();
    return true;
}

void DvbcScanner::CancelScan()
{
    cancel_.store(true);
    Cancel(5);
}

void DvbcScanner::Action()
{
    ScanConfig cfg;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg = cfg_;
    }
    const ChannelOrderProfile *orderPtr = cfg.hasOrderProfile ? &cfg.orderProfile : nullptr;

    // --- DVB-S / DVB-S2 Satellite Scan Branch (same VDR cDevice/cFilter/libsi + mcli path) ---
    if (cfg.delivery == "dvb-s") {
        std::string orb = cfg.orbitalPosition.empty() ? "S19.2E" : cfg.orbitalPosition;
        int satSource = cSource::FromString(orb.c_str());
        isyslog("avgsetup: DVB-S/S2 Sendersuche gestartet (sat=%s anbieter='%s' seeds=%zu lock=%dms si=%dms nit=%dms)",
                orb.c_str(), cfg.providerId.c_str(), cfg.satStartTransponders.size(),
                lockTimeoutMs_, siTimeoutMs_, nitWaitMs_);

        auto satDevs = FindSatDevices(satSource);
        if (satDevs.empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            snap_.phase = ScanPhase::Error;
            snap_.errorMessage = "Kein Sat-Tuner (DVB-S/S2) für " + orb + " verfügbar (NetCeiver prüfen).";
            esyslog("avgsetup: Sat-Sendersuche abgebrochen - kein DVB-S/S2 Geraet fuer %s", orb.c_str());
            return;
        }
        cDevice *scanDev = nullptr;
        for (cDevice *d : satDevs) {
            if (!d->Receiving()) { scanDev = d; break; }
        }
        if (!scanDev) {
            if (HasActiveRecordingTimer()) {
                std::lock_guard<std::mutex> lk(mu_);
                snap_.phase = ScanPhase::Error;
                snap_.errorMessage = "Alle Sat-Tuner sind durch laufende Aufnahmen belegt.";
                return;
            }
            cControl::Shutdown();
            cCondWait::SleepMs(200);
            scanDev = satDevs[0];
        }

        int origUpdate = Setup.UpdateChannels;
        Setup.UpdateChannels = 0;

        std::vector<TransponderSeed> queue = cfg.satStartTransponders;
        if (queue.empty()) {
            queue.push_back(TransponderSeed{"DVB-S2", 11494000, 0, 22000, 'H', "8PSK", "2/3"});
            queue.push_back(TransponderSeed{"DVB-S2", 11362000, 0, 22000, 'H', "8PSK", "2/3"});
        }
        std::set<std::tuple<int, char, int>> visited;
        std::map<std::string, ScannedChannel> foundById;
        bool nitApplied = false;
        std::string netName;
        int detectedNid = 0;

        {
            std::lock_guard<std::mutex> lk(mu_);
            snap_.tpTotal = static_cast<int>(queue.size());
            snap_.tpDone = 0;
        }

        size_t idx = 0;
        int scannedCount = 0;
        while (idx < queue.size() && !cancel_.load()) {
            TransponderSeed ts = queue[idx++];
            int freqBucket = (ts.freqKhz + 500) / 1000;
            if (!visited.emplace(freqBucket, ts.polarisation, ts.srate).second) continue;

            scannedCount++;
            scanDev->SetOccupied(15);
            {
                std::lock_guard<std::mutex> lk(mu_);
                snap_.currentTp = CableTransponder{ts.freqKhz, 0, ts.srate};
                snap_.tpDone = scannedCount;
                snap_.tpTotal = std::max(scannedCount, static_cast<int>(scannedCount + (queue.size() - idx)));
            }

            cChannel probeCh = MakeSatProbeChannel(satSource, ts);
            if (!scanDev->SwitchChannel(&probeCh, false)) continue;

            bool locked = false;
            int64_t tStart = MonoMs();
            while (!cancel_.load() && (MonoMs() - tStart) < lockTimeoutMs_) {
                if (scanDev->HasLock(100)) { locked = true; break; }
            }
            if (cancel_.load() || !locked) continue;

            auto *filter = new cDvbcScanFilter(!nitApplied, cfg.expectedNetworkId);
            scanDev->AttachFilter(filter);
            int64_t siStart = MonoMs();
            cDvbcScanFilter::CollectedData data;
            while (!cancel_.load()) {
                cCondWait::SleepMs(80);
                data = filter->Snapshot();
                int64_t elapsed = MonoMs() - siStart;
                bool nitReady = nitApplied || data.nitDone || elapsed >= nitWaitMs_;
                if (data.patDone && data.sdtDone && data.allPmtsDone && nitReady) break;
                if (elapsed >= siTimeoutMs_) break;
            }
            scanDev->Detach(filter);
            delete filter;
            if (cancel_.load()) break;

            if (!nitApplied && !data.satNitTransponders.empty()) {
                if (!data.networkName.empty()) netName = data.networkName;
                if (data.networkId > 0) detectedNid = data.networkId;
                for (const auto &ntp : data.satNitTransponders) {
                    int nb = (ntp.freqKhz + 500) / 1000;
                    if (visited.find(std::make_tuple(nb, ntp.polarisation, ntp.srate)) == visited.end()) {
                        queue.push_back(ntp);
                    }
                }
                if (data.nitDone) {
                    nitApplied = true;
                    isyslog("avgsetup: Sat-NIT '%s' erkannt (NID=%d, %zu Transponder)",
                            netName.c_str(), detectedNid, data.satNitTransponders.size());
                    std::lock_guard<std::mutex> lk(mu_);
                    snap_.usedNit = true;
                    snap_.detectedNetworkId = detectedNid;
                    snap_.providerConfirmed = true;
                    snap_.networkName = netName;
                    snap_.tpTotal = scannedCount + static_cast<int>(queue.size() - idx);
                }
            }

            std::string vdrParams = FormatSatVdrParams(ts);
            for (const auto &kv : data.sidToPmtPid) {
                int sid = kv.first;
                auto itPmt = data.pmtServices.find(sid);
                auto itSdt = data.sdtServices.find(sid);
                bool hasPmt = (itPmt != data.pmtServices.end() && itPmt->second.received);
                bool hasSdt = (itSdt != data.sdtServices.end());
                if (!hasPmt && !hasSdt) continue;

                ScannedChannel sc;
                sc.source = satSource;
                sc.frequencyKhz = ts.freqKhz / 1000; // VDR uses MHz for DVB-S/S2!
                sc.srate = ts.srate;
                sc.paramsOverride = vdrParams;
                sc.nid = data.onid > 0 ? data.onid : 1;
                sc.tid = data.tsid > 0 ? data.tsid : (ts.freqKhz / 1000);
                sc.sid = sid;
                if (hasSdt) {
                    sc.serviceType = itSdt->second.serviceType;
                    sc.freeCaMode = itSdt->second.freeCaMode;
                    sc.name = itSdt->second.name;
                    sc.provider = itSdt->second.provider;
                }
                if (sc.name.empty()) sc.name = "Sat-Sender " + std::to_string(sid);
                if (sc.provider.empty()) sc.provider = netName.empty() ? orb : netName;
                if (hasPmt) {
                    const auto &p = itPmt->second;
                    sc.vpid = p.vpid;
                    sc.ppid = p.ppid ? p.ppid : p.vpid;
                    sc.vtype = p.vtype;
                    sc.tpid = p.tpid;
                    memcpy(sc.apids, p.apids, sizeof(sc.apids));
                    memcpy(sc.atypes, p.atypes, sizeof(sc.atypes));
                    memcpy(sc.alangs, p.alangs, sizeof(sc.alangs));
                    memcpy(sc.dpids, p.dpids, sizeof(sc.dpids));
                    memcpy(sc.dtypes, p.dtypes, sizeof(sc.dtypes));
                    memcpy(sc.dlangs, p.dlangs, sizeof(sc.dlangs));
                    memcpy(sc.spids, p.spids, sizeof(sc.spids));
                    memcpy(sc.slangs, p.slangs, sizeof(sc.slangs));
                    memcpy(sc.subtitlingTypes, p.subtitlingTypes, sizeof(sc.subtitlingTypes));
                    memcpy(sc.compositionPageIds, p.compositionPageIds, sizeof(sc.compositionPageIds));
                    memcpy(sc.ancillaryPageIds, p.ancillaryPageIds, sizeof(sc.ancillaryPageIds));
                    memcpy(sc.caids, p.caids, sizeof(sc.caids));
                }
                if (sc.vpid == 0 && sc.apids[0] == 0 && sc.dpids[0] == 0) continue;
                std::string key = *sc.ChannelID().ToString();
                if (foundById.find(key) == foundById.end()) foundById[key] = sc;
            }
        }

        scanDev->SetOccupied(0);
        Setup.UpdateChannels = origUpdate;
        if (cancel_.load()) {
            std::lock_guard<std::mutex> lk(mu_);
            snap_.phase = ScanPhase::Cancelled;
            return;
        }
        std::vector<ScannedChannel> finalList;
        for (const auto &kv : foundById) finalList.push_back(kv.second);
        SortScannedChannels(finalList, orderPtr);
        MergeStats ms;
        if (!finalList.empty()) {
            ms = MergeScannedChannelsIntoVdr(finalList, orderPtr);
        }
        isyslog("avgsetup: Sat-Sendersuche abgeschlossen (%s): TV=%d (+%d verschl.), Radio=%d (+%d verschl.)",
                orb.c_str(), ms.tvFta, ms.tvEncrypted, ms.radioFta, ms.radioEncrypted);
        std::lock_guard<std::mutex> lk(mu_);
        snap_.tvFta = ms.tvFta;
        snap_.tvEncrypted = ms.tvEncrypted;
        snap_.radioFta = ms.radioFta;
        snap_.radioEncrypted = ms.radioEncrypted;
        snap_.tpDone = snap_.tpTotal;
        snap_.mergeStats = ms;
        snap_.phase = ScanPhase::Done;
        return;
    }

    isyslog("avgsetup: DVB-C Sendersuche gestartet (anbieter='%s' nid=%d seeds=%zu lock=%dms si=%dms nit=%dms)",
            cfg.providerId.empty() ? "auto" : cfg.providerId.c_str(),
            cfg.expectedNetworkId, cfg.startTransponders.size(),
            lockTimeoutMs_, siTimeoutMs_, nitWaitMs_);

    auto devs = FindCableDevices();
    if (devs.empty()) {
        std::lock_guard<std::mutex> lk(mu_);
        snap_.phase = ScanPhase::Error;
        snap_.errorMessage = "Kein Kabel-Tuner (DVB-C) verfügbar. Bitte NetCeiver prüfen.";
        esyslog("avgsetup: Sendersuche abgebrochen - kein DVB-C Geraet");
        return;
    }

    // Pick a free DVB-C device so active recordings are NEVER disturbed
    cDevice *scanDev = nullptr;
    for (cDevice *d : devs) {
        if (!d->Receiving()) {
            scanDev = d;
            break;
        }
    }
    if (!scanDev) {
        if (HasActiveRecordingTimer()) {
            std::lock_guard<std::mutex> lk(mu_);
            snap_.phase = ScanPhase::Error;
            snap_.errorMessage = "Alle Tuner sind durch laufende Aufnahmen belegt.";
            isyslog("avgsetup: Sendersuche verweigert - alle Tuner nehmen auf");
            return;
        }
        // Single-tuner box with only live TV: pause live transfer cleanly
        cControl::Shutdown();
        cCondWait::SleepMs(200);
        for (cDevice *d : devs) {
            if (!d->Receiving()) {
                scanDev = d;
                break;
            }
        }
        if (!scanDev) scanDev = devs[0];
    }

    int origUpdateChannels = Setup.UpdateChannels;
    Setup.UpdateChannels = 0;

    std::vector<CableTransponder> queue = cfg.startTransponders.empty()
        ? BuildDefaultCableGrid()
        : BuildProviderCableGrid(cfg);
    std::set<std::tuple<int, int, int>> visited;
    std::map<std::string, ScannedChannel> foundById;
    bool nitApplied = false;
    std::string netName;
    int detectedNid = 0;
    int cableSource = cSource::FromString("C");

    {
        std::lock_guard<std::mutex> lk(mu_);
        snap_.tpTotal = static_cast<int>(queue.size());
        snap_.tpDone = 0;
    }

    size_t idx = 0;
    int scannedCount = 0;
    while (idx < queue.size() && !cancel_.load()) {
        CableTransponder tp = queue[idx++];
        if (!visited.emplace(tp.freqKhz, tp.qam, tp.srate).second) continue;

        scannedCount++;
        scanDev->SetOccupied(15);

        {
            std::lock_guard<std::mutex> lk(mu_);
            snap_.currentTp = tp;
            snap_.tpDone = scannedCount;
            snap_.tpTotal = std::max(scannedCount, static_cast<int>(scannedCount + (queue.size() - idx)));
            snap_.signalStrength = -1;
            snap_.signalQuality = -1;
        }

        cChannel probeCh = MakeProbeChannel(tp);
        if (!scanDev->SwitchChannel(&probeCh, false)) {
            continue;
        }

        // Wait for lock in short increments so CancelScan() responds quickly
        bool locked = false;
        int64_t tStart = MonoMs();
        while (!cancel_.load() && (MonoMs() - tStart) < lockTimeoutMs_) {
            if (scanDev->HasLock(100)) {
                locked = true;
                break;
            }
        }
        if (cancel_.load()) break;
        if (!locked) {
            continue;
        }

        int sigStr = scanDev->SignalStrength();
        int sigQual = scanDev->SignalQuality();
        {
            std::lock_guard<std::mutex> lk(mu_);
            snap_.signalStrength = sigStr;
            snap_.signalQuality = sigQual;
        }

        // Attach standard VDR cFilter for PAT, SDT, NIT and dynamic PMTs
        auto *filter = new cDvbcScanFilter(!nitApplied, cfg.expectedNetworkId);
        scanDev->AttachFilter(filter);

        int64_t siStart = MonoMs();
        cDvbcScanFilter::CollectedData data;
        while (!cancel_.load()) {
            cCondWait::SleepMs(80);
            data = filter->Snapshot();
            int64_t elapsed = MonoMs() - siStart;
            int64_t effNitWait = (!data.nitTransponders.empty() && !data.nitDone)
                                     ? std::max<int64_t>(nitWaitMs_, siTimeoutMs_)
                                     : static_cast<int64_t>(nitWaitMs_);
            bool nitReady = nitApplied || data.nitDone || elapsed >= effNitWait;
            if (data.patDone && data.sdtDone && data.allPmtsDone && nitReady) {
                break;
            }
            if (elapsed >= std::max<int64_t>(siTimeoutMs_, effNitWait)) {
                break;
            }
        }

        scanDev->Detach(filter);
        delete filter;

        if (cancel_.load()) break;

        // If NIT delivered cable transponders:
        //  - Complete NIT (data.nitDone == true): switch from blind grid to exact operator NIT plan!
        //  - Partial NIT (data.nitDone == false): merge discovered transponders into queue WITHOUT
        //    discarding remaining seeds so the next transponder can deliver a complete NIT.
        if (!nitApplied && !data.nitTransponders.empty()) {
            if (!data.networkName.empty()) netName = data.networkName;
            if (data.networkId > 0) detectedNid = data.networkId;
            if (data.nitDone) {
                nitApplied = true;
                std::vector<CableTransponder> nitQueue;
                for (const auto &ntp : data.nitTransponders) {
                    if (visited.find(std::make_tuple(ntp.freqKhz, ntp.qam, ntp.srate)) == visited.end()) {
                        nitQueue.push_back(ntp);
                    }
                }
                queue = std::move(nitQueue);
                idx = 0;
                bool confirmed = (cfg.expectedNetworkId == 0) ||
                                 (detectedNid == cfg.expectedNetworkId) ||
                                 (data.onid == cfg.expectedNetworkId);
                isyslog("avgsetup: NIT Netzsuche '%s' erkannt (NID=%d, erwartet=%d, bestaetigt=%d, %zu Transponder, %zu offen)",
                        netName.c_str(), detectedNid, cfg.expectedNetworkId, confirmed ? 1 : 0,
                        data.nitTransponders.size(), queue.size());
                std::lock_guard<std::mutex> lk(mu_);
                snap_.usedNit = true;
                snap_.detectedNetworkId = detectedNid;
                snap_.providerConfirmed = confirmed;
                snap_.networkName = netName;
                snap_.tpTotal = scannedCount + static_cast<int>(queue.size());
            } else {
                size_t added = 0;
                for (const auto &ntp : data.nitTransponders) {
                    auto key = std::make_tuple(ntp.freqKhz, ntp.qam, ntp.srate);
                    if (visited.find(key) == visited.end() &&
                        std::find(queue.begin() + static_cast<ptrdiff_t>(idx), queue.end(), ntp) == queue.end()) {
                        queue.push_back(ntp);
                        added++;
                    }
                }
                isyslog("avgsetup: Teil-NIT auf %d MHz erhalten (NID=%d, %zu Transponder, +%zu gemerkt, suche weiter nach vollstaendiger NIT)",
                        tp.freqKhz / 1000, detectedNid, data.nitTransponders.size(), added);
            }
        }
        if (cfg.expectedNetworkId > 0 && data.onid == cfg.expectedNetworkId) {
            std::lock_guard<std::mutex> lk(mu_);
            snap_.providerConfirmed = true;
        }

        // Assemble services found on this transponder
        int newOnTp = 0;
        for (const auto &kv : data.sidToPmtPid) {
            int sid = kv.first;
            auto itPmt = data.pmtServices.find(sid);
            auto itSdt = data.sdtServices.find(sid);

            // Require either a valid PMT with video/audio or an SDT TV/Radio service
            bool hasPmt = (itPmt != data.pmtServices.end() && itPmt->second.received);
            bool hasSdt = (itSdt != data.sdtServices.end());
            if (!hasPmt && !hasSdt) continue;

            ScannedChannel sc;
            sc.source = cableSource;
            sc.frequencyKhz = tp.freqKhz;
            sc.srate = tp.srate;
            sc.qam = tp.qam;
            sc.nid = data.onid > 0 ? data.onid : 1;
            sc.tid = data.tsid > 0 ? data.tsid : (tp.freqKhz / 1000);
            sc.sid = sid;

            if (hasSdt) {
                sc.serviceType = itSdt->second.serviceType;
                sc.freeCaMode = itSdt->second.freeCaMode;
                sc.name = itSdt->second.name;
                sc.provider = itSdt->second.provider;
            }
            if (sc.name.empty()) {
                char nb[32];
                snprintf(nb, sizeof(nb), "Sender %d", sid);
                sc.name = nb;
            }
            if (sc.provider.empty()) sc.provider = netName.empty() ? "DVB-C" : netName;

            if (hasPmt) {
                const auto &p = itPmt->second;
                sc.vpid = p.vpid;
                sc.ppid = p.ppid ? p.ppid : p.vpid;
                sc.vtype = p.vtype;
                sc.tpid = p.tpid;
                memcpy(sc.apids, p.apids, sizeof(sc.apids));
                memcpy(sc.atypes, p.atypes, sizeof(sc.atypes));
                memcpy(sc.alangs, p.alangs, sizeof(sc.alangs));
                memcpy(sc.dpids, p.dpids, sizeof(sc.dpids));
                memcpy(sc.dtypes, p.dtypes, sizeof(sc.dtypes));
                memcpy(sc.dlangs, p.dlangs, sizeof(sc.dlangs));
                memcpy(sc.spids, p.spids, sizeof(sc.spids));
                memcpy(sc.slangs, p.slangs, sizeof(sc.slangs));
                memcpy(sc.subtitlingTypes, p.subtitlingTypes, sizeof(sc.subtitlingTypes));
                memcpy(sc.compositionPageIds, p.compositionPageIds, sizeof(sc.compositionPageIds));
                memcpy(sc.ancillaryPageIds, p.ancillaryPageIds, sizeof(sc.ancillaryPageIds));
                memcpy(sc.caids, p.caids, sizeof(sc.caids));
            }

            // Skip pure data services (no video, no audio, non-TV/Radio service_type)
            if (sc.vpid == 0 && sc.apids[0] == 0 && sc.dpids[0] == 0) {
                continue;
            }

            std::string key = *sc.ChannelID().ToString();
            if (foundById.find(key) == foundById.end()) {
                foundById[key] = sc;
                newOnTp++;
            }
        }

        if (newOnTp > 0) {
            std::vector<ScannedChannel> curList;
            curList.reserve(foundById.size());
            for (const auto &kv : foundById) curList.push_back(kv.second);
            SortScannedChannels(curList, orderPtr);

            int tvF = 0, tvE = 0, radF = 0, radE = 0, hevcN = 0;
            std::vector<ScanPreviewItem> allPrev;
            allPrev.reserve(curList.size());
            for (const auto &ch : curList) {
                bool r = ch.IsRadio();
                bool e = ch.IsEncrypted();
                bool hv = (!r && ch.vtype == 0x24);
                if (!r && !e) tvF++;
                else if (!r && e) tvE++;
                else if (r && !e) radF++;
                else radE++;
                if (hv) hevcN++;
                allPrev.push_back(ScanPreviewItem{ch.name, r, e, ch.IsHd(), hv, ch.frequencyKhz});
            }

            std::lock_guard<std::mutex> lk(mu_);
            snap_.tvFta = tvF;
            snap_.tvEncrypted = tvE;
            snap_.radioFta = radF;
            snap_.radioEncrypted = radE;
            snap_.hevcCount = hevcN;
            snap_.allFound = std::move(allPrev);
            snap_.recent.clear();
            for (size_t k = 0; k < snap_.allFound.size() && k < 10; k++) {
                snap_.recent.push_back(snap_.allFound[k]);
            }
        }
    }

    scanDev->SetOccupied(0);
    Setup.UpdateChannels = origUpdateChannels;

    if (cancel_.load()) {
        std::lock_guard<std::mutex> lk(mu_);
        snap_.phase = ScanPhase::Cancelled;
        isyslog("avgsetup: Sendersuche durch Benutzer abgebrochen");
        return;
    }

    std::vector<ScannedChannel> finalList;
    finalList.reserve(foundById.size());
    for (const auto &kv : foundById) finalList.push_back(kv.second);
    SortScannedChannels(finalList, orderPtr);

    MergeStats ms;
    if (!finalList.empty()) {
        ms = MergeScannedChannelsIntoVdr(finalList, orderPtr);
        isyslog("avgsetup: Sendersuche abgeschlossen: TV=%d (+%d verschl.), Radio=%d (+%d verschl.), Fav=%d, Timer-Kanaele=%d",
                ms.tvFta, ms.tvEncrypted, ms.radioFta, ms.radioEncrypted,
                ms.favoritesPreserved, ms.timerChannelsPreserved);
    } else {
        isyslog("avgsetup: Sendersuche abgeschlossen: 0 Sender gefunden");
    }

    std::lock_guard<std::mutex> lk(mu_);
    snap_.tpDone = snap_.tpTotal;
    snap_.mergeStats = ms;
    snap_.phase = ScanPhase::Done;
}

} // namespace avgsetup
