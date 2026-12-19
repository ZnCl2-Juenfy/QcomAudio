/*
 * qcom_audio.cpp - Xiaomi Pad 6S Pro (SM8550 / sheng) Native Windows 11 ARM64
 * PortCls WaveRT + Topology Audio Miniport Driver (Zero stdunk / Zero __chkstk)
 */
#define PUT_GUIDS_HERE
#include <portcls.h>
#include "qcom_aud_hw.h"

/* ============================================================================
 * Standalone CUnknownBase (No stdunk.h, no stdunk.lib, no operator delete)
 * ========================================================================== */
inline void *__cdecl operator new(size_t, void *p) noexcept { return p; }
void __cdecl operator delete(void *p) noexcept { if (p) ExFreePoolWithTag(p, QCOM_AUDIO_TAG); }

template <typename TDerived, typename TInterface>
class DECLSPEC_NOVTABLE CUnknownBase : public TInterface {
protected:
    volatile LONG m_RefCount;
    CUnknownBase() : m_RefCount(1) {}
    ~CUnknownBase() {}

public:
    template <typename... TArgs>
    static TDerived *Create(TArgs &&...args) {
        void *mem = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(TDerived), QCOM_AUDIO_TAG);
        if (!mem) return NULL;
        return new (mem) TDerived(static_cast<TArgs &&>(args)...);
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return (ULONG)InterlockedIncrement(&m_RefCount);
    }

    STDMETHODIMP_(ULONG) Release() override {
        ULONG rc = (ULONG)InterlockedDecrement(&m_RefCount);
        if (rc == 0) {
            TDerived *self = static_cast<TDerived *>(this);
            self->~TDerived();
            ExFreePoolWithTag(self, QCOM_AUDIO_TAG);
        }
        return rc;
    }

    STDMETHODIMP_(NTSTATUS) QueryInterface(
        _In_         REFIID InterfaceId,
        _COM_Outptr_ PVOID *Interface
    ) override {
        if (!Interface) return STATUS_INVALID_PARAMETER;
        *Interface = NULL;
        if (IsEqualGUIDAligned(InterfaceId, IID_IUnknown) ||
            static_cast<TDerived *>(this)->MatchesIID(InterfaceId)) {
            *Interface = static_cast<TInterface *>(this);
            AddRef();
            return STATUS_SUCCESS;
        }
        return STATUS_INVALID_PARAMETER;
    }
};

/* ============================================================================
 * Static GUIDs in .rdata (zero dynamic initializers / zero .CRT$XCU)
 * ========================================================================== */
static const GUID g_GuidCatAudio     = { STATIC_KSCATEGORY_AUDIO };
static const GUID g_GuidCatRender    = { STATIC_KSCATEGORY_RENDER };
static const GUID g_GuidCatRealtime  = { STATIC_KSCATEGORY_REALTIME };
static const GUID g_GuidCatTopology  = { STATIC_KSCATEGORY_TOPOLOGY };
static const GUID g_GuidNodeDac         = { STATIC_KSNODETYPE_DAC };
static const GUID g_GuidNodeAdc         = { STATIC_KSNODETYPE_ADC };
static const GUID g_GuidNodeVolume      = { STATIC_KSNODETYPE_VOLUME };
static const GUID g_GuidNodeMute        = { STATIC_KSNODETYPE_MUTE };
static const GUID g_GuidNodeSpeaker     = { STATIC_KSNODETYPE_SPEAKER };
static const GUID g_GuidNodeMicrophone  = { STATIC_KSNODETYPE_MICROPHONE };
static const GUID g_GuidNodeDisplayPort = { STATIC_KSNODETYPE_DISPLAYPORT_INTERFACE };
static const GUID g_GuidPropAudio    = { STATIC_KSPROPSETID_Audio };
static const GUID g_GuidPropJack     = { STATIC_KSPROPSETID_Jack };
static const GUID g_GuidEventPinCaps = { STATIC_KSEVENTSETID_PinCapsChange };
static const GUID g_GuidPropTypeGen  = { STATIC_KSPROPTYPESETID_General };
static const GUID g_GuidSubPcm       = { STATIC_KSDATAFORMAT_SUBTYPE_PCM };
static const GUID g_GuidFmtAudio     = { STATIC_KSDATAFORMAT_TYPE_AUDIO };
static const GUID g_GuidSpecWfx      = { STATIC_KSDATAFORMAT_SPECIFIER_WAVEFORMATEX };
static const GUID g_GuidWildcard     = { 0x00000000, 0x0000, 0x0000, { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } };

/* Global hardware engine & chained PortCls PnP/Unload/Control handlers */
static QCOM_AUD_HW      *g_Hw                    = NULL;
static PDEVICE_OBJECT    g_EqCtlDev              = NULL;
static PDRIVER_DISPATCH  g_PcPnpDispatch         = NULL;
static PDRIVER_DISPATCH  g_PcCreateDispatch      = NULL;
static PDRIVER_DISPATCH  g_PcCloseDispatch       = NULL;
static PDRIVER_DISPATCH  g_PcCleanupDispatch     = NULL;
static PDRIVER_DISPATCH  g_PcDevCtlDispatch      = NULL;
static PDRIVER_UNLOAD    g_PcUnload              = NULL;
static LONG             g_RingLogCnt    = 0;
static LONG             g_MiscLogCnt    = 0;

/* ============================================================================
 * WaveRT Stream (IMiniportWaveRTStreamNotification)
 * ========================================================================== */
static NTSTATUS SetPcmWidth(PKSDATAFORMAT fmt, bool allocated, ULONG *width) {
    if (!fmt || fmt->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEX)) return STATUS_INVALID_PARAMETER;
    const WAVEFORMATEX *wf = &((const KSDATAFORMAT_WAVEFORMATEX *)fmt)->WaveFormatEx;
    if (!IsEqualGUIDAligned(fmt->MajorFormat, g_GuidFmtAudio) ||
        !IsEqualGUIDAligned(fmt->SubFormat, g_GuidSubPcm) ||
        !IsEqualGUIDAligned(fmt->Specifier, g_GuidSpecWfx) ||
        wf->nSamplesPerSec != QCOMAUD_SAMPLE_RATE || wf->nChannels != QCOMAUD_CHANNELS ||
        !qaud_valid_from_width(wf->wBitsPerSample) ||
        wf->nBlockAlign != wf->wBitsPerSample / 4U ||
        wf->nAvgBytesPerSec != wf->nSamplesPerSec * wf->nBlockAlign) return STATUS_NO_MATCH;
    const ULONG valid = qaud_valid_from_width(wf->wBitsPerSample);
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (wf->cbSize != 22U || fmt->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE)) return STATUS_NO_MATCH;
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)wf;
        if (!IsEqualGUIDAligned(ext->SubFormat, g_GuidSubPcm) ||
            (ext->dwChannelMask && ext->dwChannelMask != KSAUDIO_SPEAKER_STEREO) ||
            ext->Samples.wValidBitsPerSample != valid) return STATUS_NO_MATCH;
    } else if (wf->wFormatTag != WAVE_FORMAT_PCM || wf->wBitsPerSample != valid) return STATUS_NO_MATCH;
    if (allocated && *width != wf->wBitsPerSample) return STATUS_INVALID_DEVICE_STATE;
    *width = wf->wBitsPerSample;
    return STATUS_SUCCESS;
}

static ULONG MatchedWidth(PKSDATARANGE match) {
    if (!match || match->FormatSize < sizeof(KSDATARANGE_AUDIO)) return 0;
    const KSDATARANGE_AUDIO *r = (const KSDATARANGE_AUDIO *)match;
    if (r->MinimumSampleFrequency != QCOMAUD_SAMPLE_RATE || r->MaximumSampleFrequency != QCOMAUD_SAMPLE_RATE ||
        r->MinimumBitsPerSample != r->MaximumBitsPerSample) return 0;
    return qaud_valid_from_width(r->MinimumBitsPerSample) ? r->MinimumBitsPerSample : 0U;
}

class CSHENGWaveRTStream : public CUnknownBase<CSHENGWaveRTStream, IMiniportWaveRTStreamNotification> {
private:
    QCOM_AUD_HW        *m_Hw;
    PPORTWAVERTSTREAM  m_PortStream;
    PMDL               m_BufferMdl;
    PVOID              m_BufferVa;
    ULONGLONG          m_BufferPa;
    ULONG              m_BufferSize;
    ULONG              m_AllocSize;
    ULONG              m_FifoBytes;
    ULONG              m_Width;
    KSSTATE            m_State;

public:
    CSHENGWaveRTStream(QCOM_AUD_HW *hw, PPORTWAVERTSTREAM portStream)
        : m_Hw(hw), m_PortStream(portStream), m_BufferMdl(NULL), m_BufferVa(NULL),
          m_BufferPa(0), m_BufferSize(0), m_AllocSize(0), m_FifoBytes(QCOMAUD_HW_FIFO_BYTES),
          m_Width(16U), m_State(KSSTATE_STOP) {
        if (m_PortStream) m_PortStream->AddRef();
    }

#ifndef QCOMAUD_VERBOSE_LOG
#define QCOMAUD_VERBOSE_LOG 0
#endif

    ~CSHENGWaveRTStream() {
#if QCOMAUD_VERBOSE_LOG
        if (InterlockedIncrement(&g_MiscLogCnt) <= 40) {
            QcomAudLogFmt("[RT] ~Stream this=%p\r\n", this);
            QcomAudLogFlush();
        }
#endif
        CleanupBuffer();
        if (m_PortStream) {
            m_PortStream->Release();
            m_PortStream = NULL;
        }
    }

    bool MatchesIID(REFIID iid) const {
        return IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStream) ||
               IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStreamNotification);
    }

    VOID CleanupBuffer() {
        if (m_Hw) {
            QcomAudHwDetachRing(m_Hw);
        }
        if (m_BufferVa && m_BufferMdl && m_PortStream) {
            m_PortStream->UnmapAllocatedPages(m_BufferVa, m_BufferMdl);
            m_BufferVa = NULL;
        }
        if (m_BufferMdl && m_PortStream) {
            m_PortStream->FreePagesFromMdl(m_BufferMdl);
            m_BufferMdl = NULL;
        }
        m_BufferPa   = 0;
        m_BufferSize = 0;
        m_AllocSize  = 0;
    }

    NTSTATUS AllocateRingCommon(
        ULONG                NotificationCount,
        ULONG                RequestedSize,
        PMDL                *AudioBufferMdl,
        ULONG               *ActualSize,
        ULONG               *OffsetFromFirstPage,
        MEMORY_CACHING_TYPE *CacheType
    ) {
        if (!AudioBufferMdl || !ActualSize || !OffsetFromFirstPage || !CacheType || !m_PortStream || !m_Hw) {
            return STATUS_INVALID_PARAMETER;
        }
        *AudioBufferMdl      = NULL;
        *ActualSize          = 0;
        *OffsetFromFirstPage = 0;
        *CacheType           = MmNonCached;

        CleanupBuffer();

        ULONG nCount = (NotificationCount >= 1U) ? NotificationCount : 2U;
        if (nCount > 8U) nCount = 8U;

        ULONG ten = (480U * qaud_host_frame(m_Width));
        ULONG gran = nCount * (ten / 2U);
        ULONG minimum = ten;
        ULONG sz = RequestedSize < minimum ? minimum : RequestedSize;
        if (sz > 32U * ten) sz = 32U * ten;
        sz = ((sz + gran - 1U) / gran) * gran;
        if (sz > 32U * ten) sz = (32U * ten / gran) * gran;

        ULONG allocSz = (sz + 0xFFFU) & ~0xFFFU;
        PHYSICAL_ADDRESS lo, hi;
        lo.QuadPart = 0;
        hi.QuadPart = 0xFFFFFFFFULL;

        /* CPortPinWaveRT::AllocateContiguousPagesForMdl allocates MmNonCached pages in PFN database */
        PMDL mdl = m_PortStream->AllocateContiguousPagesForMdl(lo, hi, allocSz);
        if (!mdl) {
            QcomAudLogFmt("[RT] AllocateContiguousPagesForMdl(%u) failed\r\n", allocSz);
            QcomAudLogFlush();
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        PVOID va = m_PortStream->MapAllocatedPages(mdl, MmNonCached);
        if (!va) {
            QcomAudLogFmt("[RT] MapAllocatedPages(MmNonCached) failed\r\n");
            QcomAudLogFlush();
            m_PortStream->FreePagesFromMdl(mdl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlZeroMemory(va, allocSz);
        ULONGLONG basePa = (ULONGLONG)m_PortStream->GetPhysicalPageAddress(mdl, 0).QuadPart;
        if (basePa == 0ULL || (basePa + allocSz) > 0x100000000ULL) {
            QcomAudLogFmt("[RT] Contiguous PA out of 32-bit range: 0x%llx\r\n", basePa);
            QcomAudLogFlush();
            m_PortStream->UnmapAllocatedPages(va, mdl);
            m_PortStream->FreePagesFromMdl(mdl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        m_BufferMdl  = mdl;
        m_BufferVa   = va;
        m_BufferPa   = basePa;
        m_BufferSize = sz;
        m_AllocSize  = allocSz;

        NTSTATUS st = QcomAudHwAttachRing(m_Hw, va, basePa, sz, allocSz, nCount, m_Width, &m_FifoBytes);
        if (!NT_SUCCESS(st)) {
            CleanupBuffer();
            return st;
        }

        *AudioBufferMdl      = mdl;
        *ActualSize          = sz;
        *OffsetFromFirstPage = 0U;
        *CacheType           = MmNonCached;
#if QCOMAUD_VERBOSE_LOG
        if (InterlockedIncrement(&g_RingLogCnt) <= 12) {
            QcomAudLogFmt("[RT] AllocRing ok n=%u req=%u sz=%u alloc=%u mdl=%p pa=0x%llx cache=%d\r\n",
                         nCount, RequestedSize, sz, allocSz, mdl, basePa, (int)*CacheType);
            QcomAudLogFlush();
        }
#endif
        return STATUS_SUCCESS;
    }

    IMP_IMiniportWaveRTStream;
    IMP_IMiniportWaveRTStreamNotification;
};

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTStream::SetFormat(_In_ PKSDATAFORMAT DataFormat) {
    return SetPcmWidth(DataFormat, m_BufferMdl != NULL, &m_Width);
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTStream::SetState(_In_ KSSTATE State) {
#if QCOMAUD_VERBOSE_LOG
    QcomAudLogFmt("[RT] SetState %d -> %d\r\n", (int)m_State, (int)State);
#endif
    NTSTATUS st = STATUS_SUCCESS;
    if (State == KSSTATE_RUN) {
        if (m_State != KSSTATE_RUN) {
            st = QcomAudHwStartStream(m_Hw);
        }
    } else if (State == KSSTATE_PAUSE) {
        if (m_State == KSSTATE_RUN) {
            QcomAudHwStopStream(m_Hw, FALSE);
        }
    } else if (State == KSSTATE_STOP || State == KSSTATE_ACQUIRE) {
        if (m_State == KSSTATE_RUN || m_State == KSSTATE_PAUSE) {
            QcomAudHwStopStream(m_Hw, (State == KSSTATE_STOP) ? TRUE : FALSE);
        } else if (State == KSSTATE_STOP) {
            QcomAudHwStopStream(m_Hw, TRUE);
        }
    }
    if (NT_SUCCESS(st)) {
        m_State = State;
    }
    return st;
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTStream::GetPosition(_Out_ PKSAUDIO_POSITION Position) {
    if (!Position || !m_Hw) return STATUS_INVALID_PARAMETER;
    QcomAudHwGetPosition(m_Hw, &Position->PlayOffset, &Position->WriteOffset);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTStream::AllocateAudioBuffer(
    _In_  ULONG                RequestedSize,
    _Out_ PMDL                *AudioBufferMdl,
    _Out_ ULONG               *ActualSize,
    _Out_ ULONG               *OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE *CacheType
) {
    return AllocateRingCommon(2U, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(VOID) CSHENGWaveRTStream::FreeAudioBuffer(
    _In_opt_ PMDL  AudioBufferMdl,
    _In_     ULONG BufferSize
) {
    UNREFERENCED_PARAMETER(AudioBufferMdl);
    UNREFERENCED_PARAMETER(BufferSize);
    CleanupBuffer();
}

STDMETHODIMP_(VOID) CSHENGWaveRTStream::GetHWLatency(_Out_ KSRTAUDIO_HWLATENCY *hwLatency) {
#if QCOMAUD_VERBOSE_LOG
    if (InterlockedIncrement(&g_MiscLogCnt) <= 40) {
        QcomAudLogFmt("[RT] GetHWLatency fifo=%u\r\n", m_FifoBytes);
        QcomAudLogFlush();
    }
#endif
    if (!hwLatency) return;
    hwLatency->FifoSize     = m_FifoBytes;
    hwLatency->ChipsetDelay = 0U;
    hwLatency->CodecDelay   = 0U;
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTStream::GetPositionRegister(_Out_ KSRTAUDIO_HWREGISTER *Register) {
#if QCOMAUD_VERBOSE_LOG
    if (InterlockedIncrement(&g_MiscLogCnt) <= 40) {
        QcomAudLogFmt("[RT] GetPositionRegister -> NOT_SUPPORTED\r\n");
        QcomAudLogFlush();
    }
#endif
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTStream::GetClockRegister(_Out_ KSRTAUDIO_HWREGISTER *Register) {
#if QCOMAUD_VERBOSE_LOG
    if (InterlockedIncrement(&g_MiscLogCnt) <= 40) {
        QcomAudLogFmt("[RT] GetClockRegister -> NOT_SUPPORTED\r\n");
        QcomAudLogFlush();
    }
#endif
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTStream::AllocateBufferWithNotification(
    _In_  ULONG                NotificationCount,
    _In_  ULONG                RequestedSize,
    _Out_ PMDL                *AudioBufferMdl,
    _Out_ ULONG               *ActualSize,
    _Out_ ULONG               *OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE *CacheType
) {
    return AllocateRingCommon(NotificationCount, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(VOID) CSHENGWaveRTStream::FreeBufferWithNotification(
    _In_ PMDL  AudioBufferMdl,
    _In_ ULONG BufferSize
) {
#if QCOMAUD_VERBOSE_LOG
    if (InterlockedIncrement(&g_RingLogCnt) <= 12) {
        QcomAudLogFmt("[RT] FreeBufferWithNotification mdl=%p sz=%u\r\n", AudioBufferMdl, BufferSize);
        QcomAudLogFlush();
    }
#endif
    UNREFERENCED_PARAMETER(AudioBufferMdl);
    UNREFERENCED_PARAMETER(BufferSize);
    CleanupBuffer();
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTStream::RegisterNotificationEvent(_In_ PKEVENT NotificationEvent) {
#if QCOMAUD_VERBOSE_LOG
    QcomAudLogFmt("[RT] RegisterNotificationEvent(%p)\r\n", NotificationEvent);
    QcomAudLogFlush();
#endif
    return QcomAudHwRegisterEvent(m_Hw, NotificationEvent);
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTStream::UnregisterNotificationEvent(_In_ PKEVENT NotificationEvent) {
#if QCOMAUD_VERBOSE_LOG
    QcomAudLogFmt("[RT] UnregisterNotificationEvent(%p)\r\n", NotificationEvent);
    QcomAudLogFlush();
#endif
    return QcomAudHwUnregisterEvent(m_Hw, NotificationEvent);
}

/* ============================================================================
 * WaveRT Miniport Descriptor & Implementation (IMiniportWaveRT)
 * ========================================================================== */
#define STEREO_PCM_RANGE(width) { \
    { sizeof(KSDATARANGE_AUDIO), 0, 0, 0, { STATIC_KSDATAFORMAT_TYPE_AUDIO }, \
      { STATIC_KSDATAFORMAT_SUBTYPE_PCM }, { STATIC_KSDATAFORMAT_SPECIFIER_WAVEFORMATEX } }, \
    QCOMAUD_CHANNELS, width, width, QCOMAUD_SAMPLE_RATE, QCOMAUD_SAMPLE_RATE }
static KSDATARANGE_AUDIO g_S16 = STEREO_PCM_RANGE(16U);
static KSDATARANGE_AUDIO g_S24Packed = STEREO_PCM_RANGE(24U);
static KSDATARANGE_AUDIO g_S24In32 = STEREO_PCM_RANGE(32U);
static PKSDATARANGE g_WaveHostPinRanges[] = {
    (PKSDATARANGE)&g_S16, (PKSDATARANGE)&g_S24In32, (PKSDATARANGE)&g_S24Packed
};

static KSDATARANGE g_AnalogBridgeRange = {
    sizeof(KSDATARANGE),
    0,
    0,
    0,
    { STATIC_KSDATAFORMAT_TYPE_AUDIO },
    { STATIC_KSDATAFORMAT_SUBTYPE_ANALOG },
    { STATIC_KSDATAFORMAT_SPECIFIER_NONE }
};

static PKSDATARANGE g_AnalogBridgeRanges[] = {
    &g_AnalogBridgeRange
};

static const PCPIN_DESCRIPTOR g_WavePins[] = {
    /* Pin 0: WaveRT Host Render Sink */
    {
        1, 1, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            RTL_NUMBER_OF(g_WaveHostPinRanges), g_WaveHostPinRanges,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_SINK,
            &g_GuidCatAudio,
            NULL,
            0
        }
    },
    /* Pin 1: WaveRT Bridge Out -> Topology Bridge In */
    {
        0, 0, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            RTL_NUMBER_OF(g_AnalogBridgeRanges), g_AnalogBridgeRanges,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &g_GuidCatAudio,
            NULL,
            0
        }
    }
};

static const PCNODE_DESCRIPTOR g_WaveNodes[] = {
    { 0, NULL, &g_GuidNodeDac, NULL }
};

static const PCCONNECTION_DESCRIPTOR g_WaveConnections[] = {
    { PCFILTER_NODE, 0, 0, KSNODEPIN_STANDARD_IN },
    { 0, KSNODEPIN_STANDARD_OUT, PCFILTER_NODE, 1 }
};

static const GUID g_WaveCategories[] = {
    { STATIC_KSCATEGORY_AUDIO },
    { STATIC_KSCATEGORY_RENDER },
    { STATIC_KSCATEGORY_REALTIME }
};

/* Windows Audio probes concrete formats on the filter before opening a pin.
 * Share the stream validator, without allocating a ring or starting hardware. */
static const GUID g_PinProperties = { STATIC_KSPROPSETID_Pin };
static NTSTATUS ProposePcm(PPCPROPERTY_REQUEST req, ULONG hostPin) {
    if (!req->Instance || req->InstanceSize < sizeof(KSP_PIN) - sizeof(KSPROPERTY))
        return STATUS_INVALID_PARAMETER;
    ULONG pin;
    RtlCopyMemory(&pin, req->Instance, sizeof(pin));
    if (pin != hostPin) return STATUS_NOT_SUPPORTED;
    if (req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        const ULONG flags = KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
        if (!req->ValueSize) {
            req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            return STATUS_BUFFER_OVERFLOW;
        }
        if (!req->Value || req->ValueSize < sizeof(ULONG)) return STATUS_BUFFER_TOO_SMALL;
        if (req->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION)) {
            KSPROPERTY_DESCRIPTION desc = {};
            desc.AccessFlags = flags;
            desc.DescriptionSize = sizeof(desc);
            desc.PropTypeSet.Set = g_GuidPropTypeGen;
            desc.PropTypeSet.Id = VT_ILLEGAL;
            RtlCopyMemory(req->Value, &desc, sizeof(desc));
            req->ValueSize = sizeof(desc);
        } else {
            RtlCopyMemory(req->Value, &flags, sizeof(flags));
            req->ValueSize = sizeof(flags);
        }
        return STATUS_SUCCESS;
    }
    if (!(req->Verb & KSPROPERTY_TYPE_SET)) return STATUS_INVALID_DEVICE_REQUEST;
    if (!req->ValueSize) {
        req->ValueSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
        return STATUS_BUFFER_OVERFLOW;
    }
    if (!req->Value || req->ValueSize < sizeof(KSDATAFORMAT_WAVEFORMATEX)) return STATUS_BUFFER_TOO_SMALL;
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE fmt = {};
    RtlCopyMemory(&fmt, req->Value, req->ValueSize < sizeof(fmt) ? req->ValueSize : sizeof(fmt));
    if (fmt.DataFormat.FormatSize > req->ValueSize) return STATUS_INVALID_PARAMETER;
    ULONG width = 0;
    return SetPcmWidth(&fmt.DataFormat, false, &width);
}
static NTSTATUS ProposeSpeaker(PPCPROPERTY_REQUEST req) { return ProposePcm(req, 0U); }
static NTSTATUS ProposeMic(PPCPROPERTY_REQUEST req) { return ProposePcm(req, 1U); }
static const PCPROPERTY_ITEM g_SpeakerProps[] = {
    { &g_PinProperties, KSPROPERTY_PIN_PROPOSEDATAFORMAT,
      PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT, ProposeSpeaker }
};
static const PCPROPERTY_ITEM g_MicProps[] = {
    { &g_PinProperties, KSPROPERTY_PIN_PROPOSEDATAFORMAT,
      PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT, ProposeMic }
};
static const PCAUTOMATION_TABLE g_SpeakerAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_SpeakerProps), g_SpeakerProps, 0, 0, NULL, 0, 0, NULL, 0
};
static const PCAUTOMATION_TABLE g_MicAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_MicProps), g_MicProps, 0, 0, NULL, 0, 0, NULL, 0
};

static PCFILTER_DESCRIPTOR g_WaveFilterDesc = {
    0,
    &g_SpeakerAuto,
    sizeof(PCPIN_DESCRIPTOR),
    RTL_NUMBER_OF(g_WavePins),
    g_WavePins,
    sizeof(PCNODE_DESCRIPTOR),
    RTL_NUMBER_OF(g_WaveNodes),
    g_WaveNodes,
    RTL_NUMBER_OF(g_WaveConnections),
    g_WaveConnections,
    RTL_NUMBER_OF(g_WaveCategories),
    g_WaveCategories
};

class CSHENGWaveRTMiniport : public CUnknownBase<CSHENGWaveRTMiniport, IMiniportWaveRT> {
private:
    QCOM_AUD_HW *m_Hw;
    PPORTWAVERT m_Port;

public:
    explicit CSHENGWaveRTMiniport(QCOM_AUD_HW *hw) : m_Hw(hw), m_Port(NULL) {}
    ~CSHENGWaveRTMiniport() {
        if (m_Port) { m_Port->Release(); m_Port = NULL; }
    }

    bool MatchesIID(REFIID iid) const {
        return IsEqualGUIDAligned(iid, IID_IMiniport) ||
               IsEqualGUIDAligned(iid, IID_IMiniportWaveRT);
    }

    IMP_IMiniportWaveRT;
};

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTMiniport::Init(
    _In_ PUNKNOWN      UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTWAVERT   Port
) {
    UNREFERENCED_PARAMETER(UnknownAdapter);
    UNREFERENCED_PARAMETER(ResourceList);
    if (!Port) return STATUS_INVALID_PARAMETER;
    m_Port = Port;
    m_Port->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTMiniport::GetDescription(_Out_ PPCFILTER_DESCRIPTOR *Description) {
    if (!Description) return STATUS_INVALID_PARAMETER;
    *Description = &g_WaveFilterDesc;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTMiniport::DataRangeIntersection(
    _In_  ULONG        PinId,
    _In_  PKSDATARANGE DataRange,
    _In_  PKSDATARANGE MatchingDataRange,
    _In_  ULONG        OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG       ResultantFormatLength
) {
    const USHORT width = (USHORT)MatchedWidth(MatchingDataRange);
    if (!width) return STATUS_NO_MATCH;
    const ULONG rate = QCOMAUD_SAMPLE_RATE;
    const USHORT bits = (USHORT)qaud_valid_from_width(width), align = (USHORT)qaud_host_frame(width);
    if (!DataRange || !ResultantFormatLength || PinId != 0U) {
        return STATUS_NOT_IMPLEMENTED;
    }
    if ((!IsEqualGUIDAligned(DataRange->MajorFormat, g_GuidFmtAudio) &&
         !IsEqualGUIDAligned(DataRange->MajorFormat, g_GuidWildcard)) ||
        (!IsEqualGUIDAligned(DataRange->SubFormat, g_GuidSubPcm) &&
         !IsEqualGUIDAligned(DataRange->SubFormat, g_GuidWildcard)) ||
        DataRange->FormatSize < sizeof(KSDATARANGE_AUDIO)) {
        return STATUS_NO_MATCH;
    }

    const KSDATARANGE_AUDIO *ar = (const KSDATARANGE_AUDIO *)DataRange;
    if (ar->MaximumChannels < QCOMAUD_CHANNELS ||
        ar->MinimumBitsPerSample > width || ar->MaximumBitsPerSample < width ||
        ar->MinimumSampleFrequency > rate   || ar->MaximumSampleFrequency < rate) {
        return STATUS_NO_MATCH;
    }

    const ULONG needSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    *ResultantFormatLength = needSize;
#if QCOMAUD_VERBOSE_LOG
    if (InterlockedIncrement(&g_MiscLogCnt) <= 40) {
        QcomAudLogFmt("[RT] DataRangeIntersection outLen=%u ch=%u hz=%u..%u bits=%u..%u\r\n",
                     OutputBufferLength, ar->MaximumChannels,
                     ar->MinimumSampleFrequency, ar->MaximumSampleFrequency,
                     ar->MinimumBitsPerSample, ar->MaximumBitsPerSample);
        QcomAudLogFlush();
    }
#endif
    if (OutputBufferLength == 0U) {
        return STATUS_BUFFER_OVERFLOW;
    }
    if (OutputBufferLength < needSize || !ResultantFormat) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    KSDATAFORMAT_WAVEFORMATEXTENSIBLE *out = (KSDATAFORMAT_WAVEFORMATEXTENSIBLE *)ResultantFormat;
    RtlZeroMemory(out, needSize);
    out->DataFormat.FormatSize                  = needSize;
    out->DataFormat.MajorFormat                 = g_GuidFmtAudio;
    out->DataFormat.SubFormat                   = g_GuidSubPcm;
    out->DataFormat.Specifier                   = g_GuidSpecWfx;
    out->DataFormat.SampleSize                  = align;
    out->WaveFormatExt.Format.wFormatTag        = WAVE_FORMAT_EXTENSIBLE;
    out->WaveFormatExt.Format.nChannels         = QCOMAUD_CHANNELS;
    out->WaveFormatExt.Format.nSamplesPerSec    = rate;
    out->WaveFormatExt.Format.wBitsPerSample    = width;
    out->WaveFormatExt.Format.nBlockAlign       = align;
    out->WaveFormatExt.Format.nAvgBytesPerSec   = rate * align;
    out->WaveFormatExt.Format.cbSize            = 22U;
    out->WaveFormatExt.Samples.wValidBitsPerSample = (USHORT)bits;
    out->WaveFormatExt.dwChannelMask            = KSAUDIO_SPEAKER_STEREO;
    out->WaveFormatExt.SubFormat                = g_GuidSubPcm;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTMiniport::GetDeviceDescription(_Out_ PDEVICE_DESCRIPTION DeviceDescription) {
    UNREFERENCED_PARAMETER(DeviceDescription);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS) CSHENGWaveRTMiniport::NewStream(
    _Out_ PMINIPORTWAVERTSTREAM *Stream,
    _In_  PPORTWAVERTSTREAM      PortStream,
    _In_  ULONG                  Pin,
    _In_  BOOLEAN                Capture,
    _In_  PKSDATAFORMAT          DataFormat
) {
    if (!Stream || !PortStream || Pin != 0U || Capture) {
        return STATUS_INVALID_PARAMETER;
    }
    *Stream = NULL;

    CSHENGWaveRTStream *s = CSHENGWaveRTStream::Create(m_Hw, PortStream);
    if (!s) return STATUS_INSUFFICIENT_RESOURCES;

    NTSTATUS st = s->SetFormat(DataFormat);
#if QCOMAUD_VERBOSE_LOG
    if (InterlockedIncrement(&g_MiscLogCnt) <= 40) {
        const WAVEFORMATEX *w = (DataFormat && DataFormat->FormatSize >= sizeof(KSDATAFORMAT_WAVEFORMATEX))
            ? &((const KSDATAFORMAT_WAVEFORMATEX *)DataFormat)->WaveFormatEx : NULL;
        QcomAudLogFmt("[RT] NewStream s=%p fmtSz=%u tag=0x%x ch=%u hz=%u bits=%u st=0x%x\r\n",
                     s, DataFormat ? DataFormat->FormatSize : 0U,
                     w ? w->wFormatTag : 0U, w ? w->nChannels : 0U,
                     w ? w->nSamplesPerSec : 0U, w ? w->wBitsPerSample : 0U, st);
        QcomAudLogFlush();
    }
#endif
    if (!NT_SUCCESS(st)) {
        s->Release();
        return st;
    }
    *Stream = s;
    return STATUS_SUCCESS;
}

/* ============================================================================
 * Topology Miniport Property Handlers & Descriptor (IMiniportTopology)
 * ========================================================================== */
static NTSTATUS TopoPropCpuResources(_In_ PPCPROPERTY_REQUEST Req) {
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize >= sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        Req->ValueSize = sizeof(ULONG);
        return STATUS_BUFFER_OVERFLOW;
    }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        if (Req->ValueSize >= sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSAUDIO_CPU_RESOURCES_NOT_HOST_CPU;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        Req->ValueSize = sizeof(ULONG);
        return STATUS_BUFFER_TOO_SMALL;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS TopoPropVolume(_In_ PPCPROPERTY_REQUEST Req) {
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        const ULONG fullSize = sizeof(KSPROPERTY_DESCRIPTION) +
                               sizeof(KSPROPERTY_MEMBERSHEADER) +
                               (QCOMAUD_CHANNELS * sizeof(KSPROPERTY_STEPPING_LONG));
        if (Req->ValueSize == 0U) {
            Req->ValueSize = fullSize;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Req->ValueSize == sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        if (Req->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION) && Req->Value) {
            PKSPROPERTY_DESCRIPTION desc = (PKSPROPERTY_DESCRIPTION)Req->Value;
            desc->AccessFlags        = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            desc->DescriptionSize    = fullSize;
            desc->PropTypeSet.Set    = g_GuidPropTypeGen;
            desc->PropTypeSet.Id     = VT_I4;
            desc->PropTypeSet.Flags  = 0U;
            desc->MembersListCount   = 1U;
            desc->Reserved           = 0U;
            if (Req->ValueSize >= fullSize) {
                PKSPROPERTY_MEMBERSHEADER mh = (PKSPROPERTY_MEMBERSHEADER)(desc + 1);
                mh->MembersFlags = KSPROPERTY_MEMBER_STEPPEDRANGES;
                mh->MembersSize  = sizeof(KSPROPERTY_STEPPING_LONG);
                mh->MembersCount = QCOMAUD_CHANNELS;
                mh->Flags        = KSPROPERTY_MEMBER_FLAG_BASICSUPPORT_MULTICHANNEL;
                PKSPROPERTY_STEPPING_LONG rng = (PKSPROPERTY_STEPPING_LONG)(mh + 1);
                for (ULONG i = 0U; i < QCOMAUD_CHANNELS; i++) {
                    rng[i].SteppingDelta        = (ULONG)QCOMAUD_VOL_STEP_DB_FIXED;
                    rng[i].Reserved             = 0U;
                    rng[i].Bounds.SignedMinimum = QCOMAUD_VOL_MIN_DB_FIXED;
                    rng[i].Bounds.SignedMaximum = QCOMAUD_VOL_MAX_DB_FIXED;
                }
                Req->ValueSize = fullSize;
            } else {
                Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            }
            return STATUS_SUCCESS;
        }
        Req->ValueSize = fullSize;
        return STATUS_BUFFER_TOO_SMALL;
    }

    LONG ch = (Req->InstanceSize >= sizeof(LONG) && Req->Instance) ? *(PLONG)Req->Instance : -1;
    if (ch < -1 || ch >= (LONG)QCOMAUD_CHANNELS) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Req->ValueSize < sizeof(LONG) || !Req->Value) {
        Req->ValueSize = sizeof(LONG);
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        *(PLONG)Req->Value = QcomAudHwGetVolume(g_Hw, ch);
        Req->ValueSize = sizeof(LONG);
        return STATUS_SUCCESS;
    }
    if (Req->Verb & KSPROPERTY_TYPE_SET) {
        QcomAudHwSetVolume(g_Hw, ch, *(PLONG)Req->Value);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS TopoPropMute(_In_ PPCPROPERTY_REQUEST Req) {
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize == 0U) {
            Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Req->ValueSize == sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        if (Req->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION) && Req->Value) {
            PKSPROPERTY_DESCRIPTION desc = (PKSPROPERTY_DESCRIPTION)Req->Value;
            desc->AccessFlags        = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            desc->DescriptionSize    = sizeof(KSPROPERTY_DESCRIPTION);
            desc->PropTypeSet.Set    = g_GuidPropTypeGen;
            desc->PropTypeSet.Id     = VT_BOOL;
            desc->PropTypeSet.Flags  = 0U;
            desc->MembersListCount   = 0U;
            desc->Reserved           = 0U;
            Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            return STATUS_SUCCESS;
        }
        Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
        return STATUS_BUFFER_TOO_SMALL;
    }

    LONG ch = (Req->InstanceSize >= sizeof(LONG) && Req->Instance) ? *(PLONG)Req->Instance : -1;
    if (ch < -1 || ch >= (LONG)QCOMAUD_CHANNELS) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Req->ValueSize < sizeof(BOOL) || !Req->Value) {
        Req->ValueSize = sizeof(BOOL);
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        *(PBOOL)Req->Value = QcomAudHwGetMute(g_Hw, ch) ? TRUE : FALSE;
        Req->ValueSize = sizeof(BOOL);
        return STATUS_SUCCESS;
    }
    if (Req->Verb & KSPROPERTY_TYPE_SET) {
        QcomAudHwSetMute(g_Hw, ch, (*(PBOOL)Req->Value != 0) ? TRUE : FALSE);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS TopoPropJackDescription(_In_ PPCPROPERTY_REQUEST Req) {
    ULONG pinId = (Req->InstanceSize >= sizeof(ULONG) && Req->Instance) ? *(PULONG)Req->Instance : (ULONG)-1;
    if (pinId != 1U) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG needSize = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION);
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize >= sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        Req->ValueSize = sizeof(ULONG);
        return STATUS_BUFFER_OVERFLOW;
    }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        if (Req->ValueSize == 0U) {
            Req->ValueSize = needSize;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Req->ValueSize < needSize || !Req->Value) {
            Req->ValueSize = needSize;
            return STATUS_BUFFER_TOO_SMALL;
        }
        PKSMULTIPLE_ITEM mi = (PKSMULTIPLE_ITEM)Req->Value;
        mi->Size  = needSize;
        mi->Count = 1U;
        PKSJACK_DESCRIPTION jd = (PKSJACK_DESCRIPTION)(mi + 1);
        jd->ChannelMapping = KSAUDIO_SPEAKER_STEREO;
        jd->Color          = 0U;
        jd->ConnectionType = eConnTypeUnknown;
        jd->GeoLocation    = eGeoLocBottom;
        jd->GenLocation    = eGenLocInternal;
        jd->PortConnection = ePortConnIntegratedDevice;
        jd->IsConnected    = TRUE;
        Req->ValueSize     = needSize;
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static const PCPROPERTY_ITEM g_TopoVolProps[] = {
    {
        &g_GuidPropAudio,
        KSPROPERTY_AUDIO_VOLUMELEVEL,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        TopoPropVolume
    },
    {
        &g_GuidPropAudio,
        KSPROPERTY_AUDIO_CPU_RESOURCES,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        TopoPropCpuResources
    }
};

static const PCAUTOMATION_TABLE g_TopoVolAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_TopoVolProps), g_TopoVolProps,
    0, 0, NULL, 0, 0, NULL, 0
};

static const PCPROPERTY_ITEM g_TopoMuteProps[] = {
    {
        &g_GuidPropAudio,
        KSPROPERTY_AUDIO_MUTE,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        TopoPropMute
    },
    {
        &g_GuidPropAudio,
        KSPROPERTY_AUDIO_CPU_RESOURCES,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        TopoPropCpuResources
    }
};

static const PCAUTOMATION_TABLE g_TopoMuteAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_TopoMuteProps), g_TopoMuteProps,
    0, 0, NULL, 0, 0, NULL, 0
};

static const PCPROPERTY_ITEM g_TopoFilterProps[] = {
    {
        &g_GuidPropJack,
        KSPROPERTY_JACK_DESCRIPTION,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        TopoPropJackDescription
    }
};

static const PCAUTOMATION_TABLE g_TopoFilterAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_TopoFilterProps), g_TopoFilterProps,
    0, 0, NULL, 0, 0, NULL, 0
};

static const PCPIN_DESCRIPTOR g_TopoPins[] = {
    /* Pin 0: Bridge In from WaveRT Pin 1 */
    {
        0, 0, 0,
        NULL,
        {
            0, NULL, 0, NULL,
            RTL_NUMBER_OF(g_AnalogBridgeRanges), g_AnalogBridgeRanges,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_NONE,
            &g_GuidCatAudio,
            NULL,
            0
        }
    },
    /* Pin 1: Physical Stereo Speaker Out */
    {
        0, 0, 0,
        NULL,
        {
            0, NULL, 0, NULL,
            RTL_NUMBER_OF(g_AnalogBridgeRanges), g_AnalogBridgeRanges,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &g_GuidNodeSpeaker,
            NULL,
            0
        }
    }
};

static const PCNODE_DESCRIPTOR g_TopoNodes[] = {
    { 0, &g_TopoVolAuto,  &g_GuidNodeVolume, NULL },
    { 0, &g_TopoMuteAuto, &g_GuidNodeMute,   NULL }
};

static const PCCONNECTION_DESCRIPTOR g_TopoConnections[] = {
    { PCFILTER_NODE, 0, 0, KSNODEPIN_STANDARD_IN },
    { 0, KSNODEPIN_STANDARD_OUT, 1, KSNODEPIN_STANDARD_IN },
    { 1, KSNODEPIN_STANDARD_OUT, PCFILTER_NODE, 1 }
};

static const GUID g_TopoCategories[] = {
    { STATIC_KSCATEGORY_AUDIO },
    { STATIC_KSCATEGORY_TOPOLOGY }
};

static PCFILTER_DESCRIPTOR g_TopoFilterDesc = {
    0,
    &g_TopoFilterAuto,
    sizeof(PCPIN_DESCRIPTOR),
    RTL_NUMBER_OF(g_TopoPins),
    g_TopoPins,
    sizeof(PCNODE_DESCRIPTOR),
    RTL_NUMBER_OF(g_TopoNodes),
    g_TopoNodes,
    RTL_NUMBER_OF(g_TopoConnections),
    g_TopoConnections,
    RTL_NUMBER_OF(g_TopoCategories),
    g_TopoCategories
};

class CSHENGTopologyMiniport : public CUnknownBase<CSHENGTopologyMiniport, IMiniportTopology> {
private:
    PPORTTOPOLOGY m_Port;

public:
    CSHENGTopologyMiniport() : m_Port(NULL) {}
    ~CSHENGTopologyMiniport() {
        if (m_Port) { m_Port->Release(); m_Port = NULL; }
    }

    bool MatchesIID(REFIID iid) const {
        return IsEqualGUIDAligned(iid, IID_IMiniport) ||
               IsEqualGUIDAligned(iid, IID_IMiniportTopology);
    }

    IMP_IMiniportTopology;
};

STDMETHODIMP_(NTSTATUS) CSHENGTopologyMiniport::Init(
    _In_ PUNKNOWN      UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTTOPOLOGY Port
) {
    UNREFERENCED_PARAMETER(UnknownAdapter);
    UNREFERENCED_PARAMETER(ResourceList);
    if (!Port) return STATUS_INVALID_PARAMETER;
    m_Port = Port;
    m_Port->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CSHENGTopologyMiniport::GetDescription(_Out_ PPCFILTER_DESCRIPTOR *Description) {
    if (!Description) return STATUS_INVALID_PARAMETER;
    *Description = &g_TopoFilterDesc;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CSHENGTopologyMiniport::DataRangeIntersection(
    _In_  ULONG        PinId,
    _In_  PKSDATARANGE DataRange,
    _In_  PKSDATARANGE MatchingDataRange,
    _In_  ULONG        OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG       ResultantFormatLength
) {
    UNREFERENCED_PARAMETER(PinId);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(MatchingDataRange);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(ResultantFormat);
    UNREFERENCED_PARAMETER(ResultantFormatLength);
    return STATUS_NOT_IMPLEMENTED;
}

/* ============================================================================
 * DisplayPort Audio (SM8550 DP0) WaveRT + Topology Subdevices ("WaveDP"/"TopoDP")
 * Backed by dedicated AudioReach DP0 graph (MODULE_ID_DISPLAY_PORT_SINK 0x07001069)
 * and live ADSP PMIC GLink Alt-Mode HPD jack detection, fully independent from
 * built-in 6-speaker playback & microphone capture.
 * ========================================================================== */
class CDpWaveRTStream : public CUnknownBase<CDpWaveRTStream, IMiniportWaveRTStreamNotification> {
private:
    QCOM_AUD_HW        *m_Hw;
    PPORTWAVERTSTREAM  m_PortStream;
    PMDL               m_BufferMdl;
    PVOID              m_BufferVa;
    ULONGLONG          m_BufferPa;
    ULONG              m_BufferSize;
    ULONG              m_AllocSize;
    ULONG              m_FifoBytes;
    KSSTATE            m_State;

public:
    CDpWaveRTStream(QCOM_AUD_HW *hw, PPORTWAVERTSTREAM portStream)
        : m_Hw(hw), m_PortStream(portStream), m_BufferMdl(NULL), m_BufferVa(NULL), m_BufferPa(0),
          m_BufferSize(0), m_AllocSize(0), m_FifoBytes(QCOMAUD_HW_FIFO_BYTES),
          m_State(KSSTATE_STOP) {
        if (m_PortStream) m_PortStream->AddRef();
    }

    ~CDpWaveRTStream() {
        CleanupBuffer();
        if (m_PortStream) {
            m_PortStream->Release();
            m_PortStream = NULL;
        }
    }

    bool MatchesIID(REFIID iid) const {
        return IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStream) ||
               IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStreamNotification);
    }

    VOID CleanupBuffer() {
        if (m_Hw) {
            QcomAudHwDpDetachRing(m_Hw);
        }
        if (m_BufferVa && m_BufferMdl && m_PortStream) {
            m_PortStream->UnmapAllocatedPages(m_BufferVa, m_BufferMdl);
            m_BufferVa = NULL;
        }
        if (m_BufferMdl && m_PortStream) {
            m_PortStream->FreePagesFromMdl(m_BufferMdl);
            m_BufferMdl = NULL;
        }
        m_BufferPa   = 0ULL;
        m_BufferSize = 0U;
        m_AllocSize  = 0U;
        m_State      = KSSTATE_STOP;
    }

    NTSTATUS AllocateRingCommon(
        ULONG                NotificationCount,
        ULONG                RequestedSize,
        PMDL                *AudioBufferMdl,
        ULONG               *ActualSize,
        ULONG               *OffsetFromFirstPage,
        MEMORY_CACHING_TYPE *CacheType
    ) {
        if (!AudioBufferMdl || !ActualSize || !OffsetFromFirstPage || !CacheType || !m_PortStream || !m_Hw) {
            return STATUS_INVALID_PARAMETER;
        }
        *AudioBufferMdl      = NULL;
        *ActualSize          = 0U;
        *OffsetFromFirstPage = 0U;
        *CacheType           = MmNonCached;

        CleanupBuffer();

        ULONG nCount = (NotificationCount >= 1U) ? NotificationCount : 2U;
        if (nCount > 8U) nCount = 8U;

        ULONG gran = nCount * QCOMAUD_5MS_BYTES;
        ULONG sz   = RequestedSize;
        if (sz < 2U * QCOMAUD_5MS_BYTES) sz = 2U * QCOMAUD_5MS_BYTES;
        sz = ((sz + gran - 1U) / gran) * gran;
        if (sz > 32U * QCOMAUD_10MS_BYTES) sz = (32U * QCOMAUD_10MS_BYTES / gran) * gran;
        if (sz < gran) sz = gran;

        ULONG allocSz = (sz + 0xFFFU) & ~0xFFFU;
        PHYSICAL_ADDRESS lo, hi;
        lo.QuadPart = 0;
        hi.QuadPart = 0xFFFFFFFFULL;

        PMDL mdl = m_PortStream->AllocateContiguousPagesForMdl(lo, hi, allocSz);
        if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;

        PVOID va = m_PortStream->MapAllocatedPages(mdl, MmNonCached);
        if (!va) {
            m_PortStream->FreePagesFromMdl(mdl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(va, allocSz);
        ULONGLONG basePa = (ULONGLONG)m_PortStream->GetPhysicalPageAddress(mdl, 0).QuadPart;

        ULONG fifoBytes = QCOMAUD_HW_FIFO_BYTES;
        NTSTATUS st = QcomAudHwDpAttachRing(m_Hw, va, basePa, sz, allocSz, nCount, &fifoBytes);
        if (!NT_SUCCESS(st)) {
            m_PortStream->UnmapAllocatedPages(va, mdl);
            m_PortStream->FreePagesFromMdl(mdl);
            return st;
        }

        m_BufferMdl  = mdl;
        m_BufferVa   = va;
        m_BufferPa   = basePa;
        m_BufferSize = sz;
        m_AllocSize  = allocSz;
        m_FifoBytes  = fifoBytes;

        *AudioBufferMdl      = mdl;
        *ActualSize          = sz;
        *OffsetFromFirstPage = 0U;
        *CacheType           = MmNonCached;
        return STATUS_SUCCESS;
    }

    IMP_IMiniportWaveRTStream;
    IMP_IMiniportWaveRTStreamNotification;
};

STDMETHODIMP_(NTSTATUS) CDpWaveRTStream::SetFormat(_In_ PKSDATAFORMAT DataFormat) {
    if (!DataFormat || DataFormat->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEX)) {
        return STATUS_INVALID_PARAMETER;
    }
    const WAVEFORMATEX *wfx = &((const KSDATAFORMAT_WAVEFORMATEX *)DataFormat)->WaveFormatEx;
    if (wfx->nChannels != QCOMAUD_CHANNELS ||
        wfx->nSamplesPerSec != QCOMAUD_SAMPLE_RATE ||
        wfx->wBitsPerSample != QCOMAUD_BITS_PER_SAMPLE) {
        return STATUS_NO_MATCH;
    }
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTStream::SetState(_In_ KSSTATE State) {
    if (!m_Hw) return STATUS_DEVICE_NOT_READY;
    if (State == KSSTATE_RUN) {
        NTSTATUS st = QcomAudHwDpStartStream(m_Hw);
        if (NT_SUCCESS(st)) m_State = KSSTATE_RUN;
        return st;
    } else if (State == KSSTATE_PAUSE) {
        QcomAudHwDpStopStream(m_Hw, FALSE);
        m_State = KSSTATE_PAUSE;
        return STATUS_SUCCESS;
    } else {
        QcomAudHwDpStopStream(m_Hw, (State == KSSTATE_STOP) ? TRUE : FALSE);
        m_State = State;
        return STATUS_SUCCESS;
    }
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTStream::GetPosition(_Out_ PKSAUDIO_POSITION Position) {
    if (!Position || !m_Hw) return STATUS_INVALID_PARAMETER;
    QcomAudHwDpGetPosition(m_Hw, &Position->PlayOffset, &Position->WriteOffset);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTStream::AllocateAudioBuffer(
    _In_  ULONG                RequestedSize,
    _Out_ PMDL                *AudioBufferMdl,
    _Out_ ULONG               *ActualSize,
    _Out_ ULONG               *OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE *CacheType
) {
    return AllocateRingCommon(2U, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(VOID) CDpWaveRTStream::FreeAudioBuffer(
    _In_opt_ PMDL  AudioBufferMdl,
    _In_     ULONG BufferSize
) {
    UNREFERENCED_PARAMETER(AudioBufferMdl);
    UNREFERENCED_PARAMETER(BufferSize);
    CleanupBuffer();
}

STDMETHODIMP_(VOID) CDpWaveRTStream::GetHWLatency(_Out_ KSRTAUDIO_HWLATENCY *hwLatency) {
    if (!hwLatency) return;
    hwLatency->FifoSize     = m_FifoBytes;
    hwLatency->ChipsetDelay = 0U;
    hwLatency->CodecDelay   = 0U;
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTStream::GetPositionRegister(_Out_ KSRTAUDIO_HWREGISTER *Register) {
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTStream::GetClockRegister(_Out_ KSRTAUDIO_HWREGISTER *Register) {
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTStream::AllocateBufferWithNotification(
    _In_  ULONG                NotificationCount,
    _In_  ULONG                RequestedSize,
    _Out_ PMDL                *AudioBufferMdl,
    _Out_ ULONG               *ActualSize,
    _Out_ ULONG               *OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE *CacheType
) {
    return AllocateRingCommon(NotificationCount, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(VOID) CDpWaveRTStream::FreeBufferWithNotification(
    _In_ PMDL  AudioBufferMdl,
    _In_ ULONG BufferSize
) {
    UNREFERENCED_PARAMETER(AudioBufferMdl);
    UNREFERENCED_PARAMETER(BufferSize);
    CleanupBuffer();
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTStream::RegisterNotificationEvent(_In_ PKEVENT NotificationEvent) {
    if (!m_Hw || !NotificationEvent) return STATUS_INVALID_PARAMETER;
    return QcomAudHwDpRegisterEvent(m_Hw, NotificationEvent);
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTStream::UnregisterNotificationEvent(_In_ PKEVENT NotificationEvent) {
    if (!m_Hw || !NotificationEvent) return STATUS_INVALID_PARAMETER;
    return QcomAudHwDpUnregisterEvent(m_Hw, NotificationEvent);
}

static KSDATARANGE_AUDIO g_DpWavePinDataRangePcm = {
    {
        sizeof(KSDATARANGE_AUDIO),
        0,
        0,
        0,
        { STATIC_KSDATAFORMAT_TYPE_AUDIO },
        { STATIC_KSDATAFORMAT_SUBTYPE_PCM },
        { STATIC_KSDATAFORMAT_SPECIFIER_WAVEFORMATEX }
    },
    QCOMAUD_CHANNELS,        /* MaximumChannels (2) */
    QCOMAUD_BITS_PER_SAMPLE, /* MinimumBitsPerSample (16) */
    QCOMAUD_BITS_PER_SAMPLE, /* MaximumBitsPerSample (16) */
    QCOMAUD_SAMPLE_RATE,     /* MinimumSampleFrequency (48000) */
    QCOMAUD_SAMPLE_RATE      /* MaximumSampleFrequency (48000) */
};

static PKSDATARANGE g_DpWaveHostPinRanges[] = {
    (PKSDATARANGE)&g_DpWavePinDataRangePcm
};

static const PCPIN_DESCRIPTOR g_DpWavePins[] = {
    /* Pin 0: WaveDP Host Render Sink */
    {
        1, 1, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            RTL_NUMBER_OF(g_DpWaveHostPinRanges), g_DpWaveHostPinRanges,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_SINK,
            &g_GuidCatAudio,
            NULL,
            0
        }
    },
    /* Pin 1: WaveDP Bridge Out -> TopoDP Bridge In */
    {
        0, 0, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            RTL_NUMBER_OF(g_AnalogBridgeRanges), g_AnalogBridgeRanges,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &g_GuidCatAudio,
            NULL,
            0
        }
    }
};

static PCFILTER_DESCRIPTOR g_DpWaveFilterDesc = {
    0,
    NULL,
    sizeof(PCPIN_DESCRIPTOR),
    RTL_NUMBER_OF(g_DpWavePins),
    g_DpWavePins,
    sizeof(PCNODE_DESCRIPTOR),
    RTL_NUMBER_OF(g_WaveNodes),
    g_WaveNodes,
    RTL_NUMBER_OF(g_WaveConnections),
    g_WaveConnections,
    RTL_NUMBER_OF(g_WaveCategories),
    g_WaveCategories
};

class CDpWaveRTMiniport : public CUnknownBase<CDpWaveRTMiniport, IMiniportWaveRT> {
private:
    PPORTWAVERT m_Port;

public:
    CDpWaveRTMiniport() : m_Port(NULL) {}
    ~CDpWaveRTMiniport() {
        if (m_Port) { m_Port->Release(); m_Port = NULL; }
    }

    bool MatchesIID(REFIID iid) const {
        return IsEqualGUIDAligned(iid, IID_IMiniport) ||
               IsEqualGUIDAligned(iid, IID_IMiniportWaveRT);
    }

    IMP_IMiniportWaveRT;
};

STDMETHODIMP_(NTSTATUS) CDpWaveRTMiniport::Init(
    _In_ PUNKNOWN      UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTWAVERT   Port
) {
    UNREFERENCED_PARAMETER(UnknownAdapter);
    UNREFERENCED_PARAMETER(ResourceList);
    if (!Port) return STATUS_INVALID_PARAMETER;
    m_Port = Port;
    m_Port->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTMiniport::GetDescription(_Out_ PPCFILTER_DESCRIPTOR *Description) {
    if (!Description) return STATUS_INVALID_PARAMETER;
    *Description = &g_DpWaveFilterDesc;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTMiniport::DataRangeIntersection(
    _In_  ULONG        PinId,
    _In_  PKSDATARANGE DataRange,
    _In_  PKSDATARANGE MatchingDataRange,
    _In_  ULONG        OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG       ResultantFormatLength
) {
    UNREFERENCED_PARAMETER(MatchingDataRange);
    if (!DataRange || !ResultantFormatLength || PinId != 0U) {
        return STATUS_NOT_IMPLEMENTED;
    }
    if ((!IsEqualGUIDAligned(DataRange->MajorFormat, g_GuidFmtAudio) &&
         !IsEqualGUIDAligned(DataRange->MajorFormat, g_GuidWildcard)) ||
        (!IsEqualGUIDAligned(DataRange->SubFormat, g_GuidSubPcm) &&
         !IsEqualGUIDAligned(DataRange->SubFormat, g_GuidWildcard)) ||
        DataRange->FormatSize < sizeof(KSDATARANGE_AUDIO)) {
        return STATUS_NO_MATCH;
    }

    const KSDATARANGE_AUDIO *ar = (const KSDATARANGE_AUDIO *)DataRange;
    if (ar->MaximumChannels < QCOMAUD_CHANNELS ||
        ar->MinimumBitsPerSample > QCOMAUD_BITS_PER_SAMPLE ||
        ar->MaximumBitsPerSample < QCOMAUD_BITS_PER_SAMPLE ||
        ar->MinimumSampleFrequency > QCOMAUD_SAMPLE_RATE ||
        ar->MaximumSampleFrequency < QCOMAUD_SAMPLE_RATE) {
        return STATUS_NO_MATCH;
    }

    const ULONG bits = QCOMAUD_BITS_PER_SAMPLE;
    const ULONG rate = QCOMAUD_SAMPLE_RATE;

    const ULONG needSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    *ResultantFormatLength = needSize;
    if (OutputBufferLength == 0U) {
        return STATUS_BUFFER_OVERFLOW;
    }
    if (OutputBufferLength < needSize || !ResultantFormat) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    USHORT blockAlign = (USHORT)((2U * bits) / 8U);
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE *out = (KSDATAFORMAT_WAVEFORMATEXTENSIBLE *)ResultantFormat;
    RtlZeroMemory(out, needSize);
    out->DataFormat.FormatSize                      = needSize;
    out->DataFormat.MajorFormat                     = g_GuidFmtAudio;
    out->DataFormat.SubFormat                       = g_GuidSubPcm;
    out->DataFormat.Specifier                       = g_GuidSpecWfx;
    out->DataFormat.SampleSize                      = blockAlign;
    out->WaveFormatExt.Format.wFormatTag            = WAVE_FORMAT_EXTENSIBLE;
    out->WaveFormatExt.Format.nChannels             = 2U;
    out->WaveFormatExt.Format.nSamplesPerSec        = rate;
    out->WaveFormatExt.Format.wBitsPerSample        = (USHORT)bits;
    out->WaveFormatExt.Format.nBlockAlign           = blockAlign;
    out->WaveFormatExt.Format.nAvgBytesPerSec       = rate * (ULONG)blockAlign;
    out->WaveFormatExt.Format.cbSize                = 22U;
    out->WaveFormatExt.Samples.wValidBitsPerSample  = (USHORT)bits;
    out->WaveFormatExt.dwChannelMask                = KSAUDIO_SPEAKER_STEREO;
    out->WaveFormatExt.SubFormat                    = g_GuidSubPcm;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTMiniport::GetDeviceDescription(_Out_ PDEVICE_DESCRIPTION DeviceDescription) {
    UNREFERENCED_PARAMETER(DeviceDescription);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS) CDpWaveRTMiniport::NewStream(
    _Out_ PMINIPORTWAVERTSTREAM *Stream,
    _In_  PPORTWAVERTSTREAM      PortStream,
    _In_  ULONG                  Pin,
    _In_  BOOLEAN                Capture,
    _In_  PKSDATAFORMAT          DataFormat
) {
    if (!Stream || !PortStream || Pin != 0U || Capture || !g_Hw) {
        return STATUS_INVALID_PARAMETER;
    }
    *Stream = NULL;

    CDpWaveRTStream *s = CDpWaveRTStream::Create(g_Hw, PortStream);
    if (!s) return STATUS_INSUFFICIENT_RESOURCES;

    NTSTATUS st = s->SetFormat(DataFormat);
    if (!NT_SUCCESS(st)) {
        s->Release();
        return st;
    }
    *Stream = s;
    return STATUS_SUCCESS;
}

/* DisplayPort Audio Topology Miniport ("TopoDP") */
static NTSTATUS DpTopoPropVolume(_In_ PPCPROPERTY_REQUEST Req) {
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        const ULONG fullSize = sizeof(KSPROPERTY_DESCRIPTION) +
                               sizeof(KSPROPERTY_MEMBERSHEADER) +
                               (QCOMAUD_CHANNELS * sizeof(KSPROPERTY_STEPPING_LONG));
        if (Req->ValueSize == 0U) {
            Req->ValueSize = fullSize;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Req->ValueSize == sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        if (Req->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION) && Req->Value) {
            PKSPROPERTY_DESCRIPTION desc = (PKSPROPERTY_DESCRIPTION)Req->Value;
            desc->AccessFlags        = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            desc->DescriptionSize    = fullSize;
            desc->PropTypeSet.Set    = g_GuidPropTypeGen;
            desc->PropTypeSet.Id     = VT_I4;
            desc->PropTypeSet.Flags  = 0U;
            desc->MembersListCount   = 1U;
            desc->Reserved           = 0U;
            if (Req->ValueSize >= fullSize) {
                PKSPROPERTY_MEMBERSHEADER mh = (PKSPROPERTY_MEMBERSHEADER)(desc + 1);
                mh->MembersFlags = KSPROPERTY_MEMBER_STEPPEDRANGES;
                mh->MembersSize  = sizeof(KSPROPERTY_STEPPING_LONG);
                mh->MembersCount = QCOMAUD_CHANNELS;
                mh->Flags        = KSPROPERTY_MEMBER_FLAG_BASICSUPPORT_MULTICHANNEL;
                PKSPROPERTY_STEPPING_LONG rng = (PKSPROPERTY_STEPPING_LONG)(mh + 1);
                for (ULONG i = 0U; i < QCOMAUD_CHANNELS; i++) {
                    rng[i].SteppingDelta        = (ULONG)QCOMAUD_VOL_STEP_DB_FIXED;
                    rng[i].Reserved             = 0U;
                    rng[i].Bounds.SignedMinimum = QCOMAUD_VOL_MIN_DB_FIXED;
                    rng[i].Bounds.SignedMaximum = QCOMAUD_VOL_MAX_DB_FIXED;
                }
                Req->ValueSize = fullSize;
            } else {
                Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            }
            return STATUS_SUCCESS;
        }
        Req->ValueSize = fullSize;
        return STATUS_BUFFER_TOO_SMALL;
    }

    LONG ch = (Req->InstanceSize >= sizeof(LONG) && Req->Instance) ? *(PLONG)Req->Instance : -1;
    if (ch < -1 || ch >= (LONG)QCOMAUD_CHANNELS) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Req->ValueSize < sizeof(LONG) || !Req->Value) {
        Req->ValueSize = sizeof(LONG);
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        *(PLONG)Req->Value = QcomAudHwDpGetVolume(g_Hw, ch);
        Req->ValueSize = sizeof(LONG);
        return STATUS_SUCCESS;
    }
    if (Req->Verb & KSPROPERTY_TYPE_SET) {
        QcomAudHwDpSetVolume(g_Hw, ch, *(PLONG)Req->Value);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS DpTopoPropMute(_In_ PPCPROPERTY_REQUEST Req) {
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize == 0U) {
            Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Req->ValueSize == sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        if (Req->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION) && Req->Value) {
            PKSPROPERTY_DESCRIPTION desc = (PKSPROPERTY_DESCRIPTION)Req->Value;
            desc->AccessFlags        = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            desc->DescriptionSize    = sizeof(KSPROPERTY_DESCRIPTION);
            desc->PropTypeSet.Set    = g_GuidPropTypeGen;
            desc->PropTypeSet.Id     = VT_BOOL;
            desc->PropTypeSet.Flags  = 0U;
            desc->MembersListCount   = 0U;
            desc->Reserved           = 0U;
            Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            return STATUS_SUCCESS;
        }
        Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
        return STATUS_BUFFER_TOO_SMALL;
    }

    LONG ch = (Req->InstanceSize >= sizeof(LONG) && Req->Instance) ? *(PLONG)Req->Instance : -1;
    if (ch < -1 || ch >= (LONG)QCOMAUD_CHANNELS) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Req->ValueSize < sizeof(BOOL) || !Req->Value) {
        Req->ValueSize = sizeof(BOOL);
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        *(PBOOL)Req->Value = QcomAudHwDpGetMute(g_Hw, ch) ? TRUE : FALSE;
        Req->ValueSize = sizeof(BOOL);
        return STATUS_SUCCESS;
    }
    if (Req->Verb & KSPROPERTY_TYPE_SET) {
        BOOLEAN m = (*(PBOOL)Req->Value != 0) ? TRUE : FALSE;
        QcomAudHwDpSetMute(g_Hw, ch, m);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS DpTopoPropJackDescription(_In_ PPCPROPERTY_REQUEST Req) {
    ULONG pinId = (Req->InstanceSize >= sizeof(ULONG) && Req->Instance) ? *(PULONG)Req->Instance : (ULONG)-1;
    if (pinId != 1U) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG needSize = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION);
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize >= sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        Req->ValueSize = sizeof(ULONG);
        return STATUS_BUFFER_OVERFLOW;
    }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        if (Req->ValueSize == 0U) {
            Req->ValueSize = needSize;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Req->ValueSize < needSize || !Req->Value) {
            Req->ValueSize = needSize;
            return STATUS_BUFFER_TOO_SMALL;
        }
        PKSMULTIPLE_ITEM mi = (PKSMULTIPLE_ITEM)Req->Value;
        mi->Size  = needSize;
        mi->Count = 1U;
        PKSJACK_DESCRIPTION jd = (PKSJACK_DESCRIPTION)(mi + 1);
        jd->ChannelMapping = KSAUDIO_SPEAKER_STEREO;
        jd->Color          = 0U;
        jd->ConnectionType = eConnTypeOtherDigital;
        jd->GeoLocation    = eGeoLocHDMI;
        jd->GenLocation    = eGenLocPrimaryBox;
        jd->PortConnection = ePortConnJack;
        jd->IsConnected    = QcomAudHwDpIsConnected(g_Hw) ? TRUE : FALSE;
        Req->ValueSize     = needSize;
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS DpTopoPropJackDescription2(_In_ PPCPROPERTY_REQUEST Req) {
    ULONG pinId = (Req->InstanceSize >= sizeof(ULONG) && Req->Instance) ? *(PULONG)Req->Instance : (ULONG)-1;
    if (pinId != 1U) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG needSize = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION2);
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize >= sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        Req->ValueSize = sizeof(ULONG);
        return STATUS_BUFFER_OVERFLOW;
    }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        if (Req->ValueSize == 0U) {
            Req->ValueSize = needSize;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Req->ValueSize < needSize || !Req->Value) {
            Req->ValueSize = needSize;
            return STATUS_BUFFER_TOO_SMALL;
        }
        PKSMULTIPLE_ITEM mi = (PKSMULTIPLE_ITEM)Req->Value;
        mi->Size  = needSize;
        mi->Count = 1U;
        PKSJACK_DESCRIPTION2 jd2 = (PKSJACK_DESCRIPTION2)(mi + 1);
        jd2->DeviceStateInfo  = 0U;
        jd2->JackCapabilities = JACKDESC2_PRESENCE_DETECT_CAPABILITY;
        Req->ValueSize        = needSize;
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS DpTopoEventJackInfoChange(_In_ PPCEVENT_REQUEST Req);

static const PCPROPERTY_ITEM g_DpTopoVolProps[] = {
    {
        &g_GuidPropAudio,
        KSPROPERTY_AUDIO_VOLUMELEVEL,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        DpTopoPropVolume
    },
    {
        &g_GuidPropAudio,
        KSPROPERTY_AUDIO_CPU_RESOURCES,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        TopoPropCpuResources
    }
};

static const PCAUTOMATION_TABLE g_DpTopoVolAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_DpTopoVolProps), g_DpTopoVolProps,
    0, 0, NULL, 0, 0, NULL, 0
};

static const PCPROPERTY_ITEM g_DpTopoMuteProps[] = {
    {
        &g_GuidPropAudio,
        KSPROPERTY_AUDIO_MUTE,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        DpTopoPropMute
    },
    {
        &g_GuidPropAudio,
        KSPROPERTY_AUDIO_CPU_RESOURCES,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        TopoPropCpuResources
    }
};

static const PCAUTOMATION_TABLE g_DpTopoMuteAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_DpTopoMuteProps), g_DpTopoMuteProps,
    0, 0, NULL, 0, 0, NULL, 0
};

static const PCPROPERTY_ITEM g_DpTopoFilterProps[] = {
    {
        &g_GuidPropJack,
        KSPROPERTY_JACK_DESCRIPTION,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        DpTopoPropJackDescription
    },
    {
        &g_GuidPropJack,
        KSPROPERTY_JACK_DESCRIPTION2,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        DpTopoPropJackDescription2
    }
};

static const PCEVENT_ITEM g_DpTopoFilterEvents[] = {
    {
        &g_GuidEventPinCaps,
        KSEVENT_PINCAPS_JACKINFOCHANGE,
        PCEVENT_ITEM_FLAG_ENABLE | PCEVENT_ITEM_FLAG_BASICSUPPORT,
        DpTopoEventJackInfoChange
    }
};

static const PCAUTOMATION_TABLE g_DpTopoFilterAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_DpTopoFilterProps), g_DpTopoFilterProps,
    0, 0, NULL,
    sizeof(PCEVENT_ITEM), RTL_NUMBER_OF(g_DpTopoFilterEvents), g_DpTopoFilterEvents,
    0
};

static const PCPIN_DESCRIPTOR g_DpTopoPins[] = {
    /* Pin 0: Bridge In from WaveDP Pin 1 */
    {
        0, 0, 0,
        NULL,
        {
            0, NULL, 0, NULL,
            RTL_NUMBER_OF(g_AnalogBridgeRanges), g_AnalogBridgeRanges,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_NONE,
            &g_GuidCatAudio,
            NULL,
            0
        }
    },
    /* Pin 1: Digital DisplayPort Audio Out (SM8550 DP0) */
    {
        0, 0, 0,
        NULL,
        {
            0, NULL, 0, NULL,
            RTL_NUMBER_OF(g_AnalogBridgeRanges), g_AnalogBridgeRanges,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &g_GuidNodeDisplayPort,
            NULL,
            0
        }
    }
};

static const PCNODE_DESCRIPTOR g_DpTopoNodes[] = {
    { 0, &g_DpTopoVolAuto,  &g_GuidNodeVolume, NULL },
    { 0, &g_DpTopoMuteAuto, &g_GuidNodeMute,   NULL }
};

static PCFILTER_DESCRIPTOR g_DpTopoFilterDesc = {
    0,
    &g_DpTopoFilterAuto,
    sizeof(PCPIN_DESCRIPTOR),
    RTL_NUMBER_OF(g_DpTopoPins),
    g_DpTopoPins,
    sizeof(PCNODE_DESCRIPTOR),
    RTL_NUMBER_OF(g_DpTopoNodes),
    g_DpTopoNodes,
    RTL_NUMBER_OF(g_TopoConnections),
    g_TopoConnections,
    RTL_NUMBER_OF(g_TopoCategories),
    g_TopoCategories
};

class CDpTopologyMiniport : public CUnknownBase<CDpTopologyMiniport, IMiniportTopology> {
private:
    PPORTTOPOLOGY m_Port;
    PPORTEVENTS   m_PortEvents;

    static VOID OnDpJackChanged(PVOID Context, BOOLEAN Connected) {
        CDpTopologyMiniport *self = static_cast<CDpTopologyMiniport *>(Context);
        QcomAudLogFmt("[DP-AUD] TopoDP OnDpJackChanged conn=%d portEvents=%p\r\n",
                      Connected ? 1 : 0, self ? self->m_PortEvents : NULL);
        QcomAudLogFlush();
        if (self && self->m_PortEvents) {
            self->m_PortEvents->GenerateEventList(
                (GUID *)&g_GuidEventPinCaps,
                KSEVENT_PINCAPS_JACKINFOCHANGE,
                TRUE,        /* PinEvent */
                1U,          /* Pin 1 = DisplayPort Out */
                FALSE,       /* NodeEvent */
                (ULONG)-1
            );
        }
    }

public:
    CDpTopologyMiniport() : m_Port(NULL), m_PortEvents(NULL) {}
    ~CDpTopologyMiniport() {
        if (g_Hw) {
            QcomAudHwSetDpJackCallback(g_Hw, NULL, NULL);
        }
        if (m_PortEvents) { m_PortEvents->Release(); m_PortEvents = NULL; }
        if (m_Port) { m_Port->Release(); m_Port = NULL; }
    }

    VOID AddJackEvent(PKSEVENT_ENTRY Entry) {
        if (m_PortEvents && Entry) {
            m_PortEvents->AddEventToEventList(Entry);
        }
    }

    bool MatchesIID(REFIID iid) const {
        return IsEqualGUIDAligned(iid, IID_IMiniport) ||
               IsEqualGUIDAligned(iid, IID_IMiniportTopology);
    }

    IMP_IMiniportTopology;
};

static NTSTATUS DpTopoEventJackInfoChange(_In_ PPCEVENT_REQUEST Req) {
    if (!Req) return STATUS_INVALID_PARAMETER;
    if (Req->Verb == PCEVENT_VERB_ADD && Req->EventEntry && Req->MajorTarget) {
        CDpTopologyMiniport *mini = static_cast<CDpTopologyMiniport *>(Req->MajorTarget);
        mini->AddJackEvent(Req->EventEntry);
    }
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CDpTopologyMiniport::Init(
    _In_ PUNKNOWN      UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTTOPOLOGY Port
) {
    UNREFERENCED_PARAMETER(UnknownAdapter);
    UNREFERENCED_PARAMETER(ResourceList);
    if (!Port) return STATUS_INVALID_PARAMETER;
    m_Port = Port;
    m_Port->AddRef();
    (void)Port->QueryInterface(IID_IPortEvents, (PVOID *)&m_PortEvents);
    if (g_Hw) {
        QcomAudHwSetDpJackCallback(g_Hw, OnDpJackChanged, this);
    }
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CDpTopologyMiniport::GetDescription(_Out_ PPCFILTER_DESCRIPTOR *Description) {
    if (!Description) return STATUS_INVALID_PARAMETER;
    *Description = &g_DpTopoFilterDesc;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CDpTopologyMiniport::DataRangeIntersection(
    _In_  ULONG        PinId,
    _In_  PKSDATARANGE DataRange,
    _In_  PKSDATARANGE MatchingDataRange,
    _In_  ULONG        OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG       ResultantFormatLength
) {
    UNREFERENCED_PARAMETER(PinId);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(MatchingDataRange);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(ResultantFormat);
    UNREFERENCED_PARAMETER(ResultantFormatLength);
    return STATUS_NOT_IMPLEMENTED;
}

/* ============================================================================
 * Internal Stereo Microphone Capture WaveRT + Topology ("WaveMic" / "TopoMic")
 *   WCD9380 AMIC1/5 (ADC1/4) -> SoundWire TX -> LPASS TX Macro -> TX_CODEC_DMA_TX_3
 * ========================================================================== */
class CMicWaveRTStream : public CUnknownBase<CMicWaveRTStream, IMiniportWaveRTStreamNotification> {
private:
    QCOM_AUD_HW       *m_Hw;
    PPORTWAVERTSTREAM  m_PortStream;
    PMDL               m_BufferMdl;
    PVOID              m_BufferVa;
    ULONGLONG          m_BufferPa;
    ULONG              m_BufferSize;
    ULONG              m_AllocSize;
    ULONG              m_FifoBytes;
    ULONG              m_Width;
    KSSTATE            m_State;

    VOID CleanupBuffer() {
        if (m_Hw) QcomAudHwCapDetachRing(m_Hw);
        if (m_BufferVa && m_BufferMdl && m_PortStream) {
            m_PortStream->UnmapAllocatedPages(m_BufferVa, m_BufferMdl);
        }
        if (m_BufferMdl && m_PortStream) {
            m_PortStream->FreePagesFromMdl(m_BufferMdl);
            m_BufferMdl = NULL;
        }
        m_BufferVa = NULL; m_BufferPa = 0; m_BufferSize = 0; m_AllocSize = 0;
    }

    NTSTATUS AllocateRingCommon(
        ULONG NotificationCount, ULONG RequestedSize, PMDL *AudioBufferMdl,
        ULONG *ActualSize, ULONG *OffsetFromFirstPage, MEMORY_CACHING_TYPE *CacheType
    ) {
        if (!AudioBufferMdl || !ActualSize || !OffsetFromFirstPage || !CacheType || !m_PortStream) {
            return STATUS_INVALID_PARAMETER;
        }
        CleanupBuffer();

        ULONG align = qaud_host_frame(m_Width);
        ULONG ringSz = RequestedSize > 256U * 1024U ? 256U * 1024U / align * align : (RequestedSize + align - 1U) / align * align;
        if (ringSz < (480U * qaud_host_frame(m_Width)) * 2U) ringSz = (480U * qaud_host_frame(m_Width)) * 2U;
        ULONG allocSz = (ringSz + PAGE_SIZE - 1U) & ~(PAGE_SIZE - 1U);

        PHYSICAL_ADDRESS lo, hi;
        lo.QuadPart = 0; hi.QuadPart = 0xFFFFFFFFULL;
        PMDL mdl = m_PortStream->AllocateContiguousPagesForMdl(lo, hi, allocSz);
        if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;

        PVOID va = m_PortStream->MapAllocatedPages(mdl, MmNonCached);
        if (!va) {
            m_PortStream->FreePagesFromMdl(mdl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(va, allocSz);

        m_BufferMdl  = mdl;
        m_BufferVa   = va;
        m_BufferPa   = (ULONGLONG)m_PortStream->GetPhysicalPageAddress(mdl, 0).QuadPart;
        m_BufferSize = ringSz;
        m_AllocSize  = allocSz;

        NTSTATUS st = QcomAudHwCapAttachRing(m_Hw, va, m_BufferPa, ringSz, allocSz, NotificationCount, m_Width, &m_FifoBytes);
        if (!NT_SUCCESS(st)) {
            CleanupBuffer();
            return st;
        }
        *AudioBufferMdl      = mdl;
        *ActualSize          = ringSz;
        *OffsetFromFirstPage = 0U;
        *CacheType           = MmNonCached;
        return STATUS_SUCCESS;
    }

public:
    CMicWaveRTStream(QCOM_AUD_HW *hw, PPORTWAVERTSTREAM ps)
        : m_Hw(hw), m_PortStream(ps), m_BufferMdl(NULL), m_BufferVa(NULL),
          m_BufferPa(0), m_BufferSize(0), m_AllocSize(0), m_FifoBytes(QCOMAUD_HW_FIFO_BYTES),
          m_Width(16U), m_State(KSSTATE_STOP) {
        if (m_PortStream) m_PortStream->AddRef();
    }
    ~CMicWaveRTStream() {
        CleanupBuffer();
        if (m_PortStream) { m_PortStream->Release(); m_PortStream = NULL; }
    }

    bool MatchesIID(REFIID iid) const {
        return IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStream) ||
               IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStreamNotification);
    }

    STDMETHODIMP_(NTSTATUS) SetFormat(_In_ PKSDATAFORMAT DataFormat) {
        return SetPcmWidth(DataFormat, m_BufferMdl != NULL, &m_Width);
    }

    STDMETHODIMP_(NTSTATUS) SetState(_In_ KSSTATE State) {
        NTSTATUS st = STATUS_SUCCESS;
        if (State == KSSTATE_RUN && m_State != KSSTATE_RUN) {
            st = QcomAudHwCapStartStream(m_Hw);
        } else if (m_State == KSSTATE_RUN && State != KSSTATE_RUN) {
            QcomAudHwCapStopStream(m_Hw, (State == KSSTATE_STOP) ? TRUE : FALSE);
        } else if (State == KSSTATE_STOP && m_State != KSSTATE_STOP) {
            QcomAudHwCapStopStream(m_Hw, TRUE);
        }
        if (!NT_SUCCESS(st) || QCOMAUD_VERBOSE_LOG) {
            QcomAudLogFmt("[MIC-RT] SetState %d -> %d st=0x%x\r\n", (int)m_State, (int)State, (unsigned)st);
            QcomAudLogFlush();
        }
        if (NT_SUCCESS(st)) m_State = State;
        return st;
    }

    STDMETHODIMP_(NTSTATUS) GetPosition(_Out_ PKSAUDIO_POSITION Position) {
        if (!Position) return STATUS_INVALID_PARAMETER;
        ULONGLONG w = 0, r = 0;
        QcomAudHwCapGetPosition(m_Hw, &w, &r);
        Position->PlayOffset  = r;
        Position->WriteOffset = w;
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) AllocateAudioBuffer(
        _In_ ULONG RequestedSize, _Out_ PMDL *AudioBufferMdl, _Out_ ULONG *ActualSize,
        _Out_ ULONG *OffsetFromFirstPage, _Out_ MEMORY_CACHING_TYPE *CacheType
    ) {
        return AllocateRingCommon(0U, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
    }

    STDMETHODIMP_(VOID) FreeAudioBuffer(_In_opt_ PMDL AudioBufferMdl, _In_ ULONG BufferSize) {
        UNREFERENCED_PARAMETER(AudioBufferMdl); UNREFERENCED_PARAMETER(BufferSize);
        CleanupBuffer();
    }

    STDMETHODIMP_(VOID) GetHWLatency(_Out_ KSRTAUDIO_HWLATENCY *hwLatency) {
        if (!hwLatency) return;
        hwLatency->FifoSize     = m_FifoBytes;
        hwLatency->ChipsetDelay = 0U;
        hwLatency->CodecDelay   = 0U;
    }

    STDMETHODIMP_(NTSTATUS) GetPositionRegister(_Out_ KSRTAUDIO_HWREGISTER *Register) {
        UNREFERENCED_PARAMETER(Register);
        return STATUS_NOT_SUPPORTED;
    }

    STDMETHODIMP_(NTSTATUS) GetClockRegister(_Out_ KSRTAUDIO_HWREGISTER *Register) {
        UNREFERENCED_PARAMETER(Register);
        return STATUS_NOT_SUPPORTED;
    }

    STDMETHODIMP_(NTSTATUS) AllocateBufferWithNotification(
        _In_ ULONG NotificationCount, _In_ ULONG RequestedSize, _Out_ PMDL *AudioBufferMdl,
        _Out_ ULONG *ActualSize, _Out_ ULONG *OffsetFromFirstPage, _Out_ MEMORY_CACHING_TYPE *CacheType
    ) {
        return AllocateRingCommon(NotificationCount, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
    }

    STDMETHODIMP_(VOID) FreeBufferWithNotification(_In_ PMDL AudioBufferMdl, _In_ ULONG BufferSize) {
        UNREFERENCED_PARAMETER(AudioBufferMdl); UNREFERENCED_PARAMETER(BufferSize);
        CleanupBuffer();
    }

    STDMETHODIMP_(NTSTATUS) RegisterNotificationEvent(_In_ PKEVENT NotificationEvent) {
        return QcomAudHwCapRegisterEvent(m_Hw, NotificationEvent);
    }

    STDMETHODIMP_(NTSTATUS) UnregisterNotificationEvent(_In_ PKEVENT NotificationEvent) {
        return QcomAudHwCapUnregisterEvent(m_Hw, NotificationEvent);
    }
};

static const PCPIN_DESCRIPTOR g_MicWavePins[] = {
    /* Pin 0: Bridge In from TopoMic Pin 1 */
    {
        0, 0, 0, NULL,
        {
            0, NULL, 0, NULL,
            RTL_NUMBER_OF(g_AnalogBridgeRanges), g_AnalogBridgeRanges,
            KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE,
            &g_GuidCatAudio, NULL, 0
        }
    },
    /* Pin 1: WaveRT Host Capture Out (48 kHz stereo S16, S24-in-32 or packed S24) */
    {
        1, 1, 0, NULL,
        {
            0, NULL, 0, NULL,
            RTL_NUMBER_OF(g_WaveHostPinRanges), g_WaveHostPinRanges,
            KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_SINK,
            &g_GuidCatAudio, NULL, 0
        }
    }
};

static const PCNODE_DESCRIPTOR g_MicWaveNodes[] = {
    { 0, NULL, &g_GuidNodeAdc, NULL }
};

static const PCCONNECTION_DESCRIPTOR g_MicWaveConnections[] = {
    { PCFILTER_NODE, 0, 0, KSNODEPIN_STANDARD_IN },
    { 0, KSNODEPIN_STANDARD_OUT, PCFILTER_NODE, 1 }
};

static const GUID g_MicWaveCategories[] = {
    { STATIC_KSCATEGORY_AUDIO },
    { STATIC_KSCATEGORY_CAPTURE },
    { STATIC_KSCATEGORY_REALTIME }
};

static PCFILTER_DESCRIPTOR g_MicWaveFilterDesc = {
    0, &g_MicAuto,
    sizeof(PCPIN_DESCRIPTOR), RTL_NUMBER_OF(g_MicWavePins), g_MicWavePins,
    sizeof(PCNODE_DESCRIPTOR), RTL_NUMBER_OF(g_MicWaveNodes), g_MicWaveNodes,
    RTL_NUMBER_OF(g_MicWaveConnections), g_MicWaveConnections,
    RTL_NUMBER_OF(g_MicWaveCategories), g_MicWaveCategories
};

class CMicWaveRTMiniport : public CUnknownBase<CMicWaveRTMiniport, IMiniportWaveRT> {
private:
    QCOM_AUD_HW *m_Hw;
    PPORTWAVERT  m_Port;

public:
    explicit CMicWaveRTMiniport(QCOM_AUD_HW *hw) : m_Hw(hw), m_Port(NULL) {}
    ~CMicWaveRTMiniport() {
        if (m_Port) { m_Port->Release(); m_Port = NULL; }
    }

    bool MatchesIID(REFIID iid) const {
        return IsEqualGUIDAligned(iid, IID_IMiniport) ||
               IsEqualGUIDAligned(iid, IID_IMiniportWaveRT);
    }

    STDMETHODIMP_(NTSTATUS) Init(
        _In_ PUNKNOWN UnknownAdapter, _In_ PRESOURCELIST ResourceList, _In_ PPORTWAVERT Port
    ) {
        UNREFERENCED_PARAMETER(UnknownAdapter); UNREFERENCED_PARAMETER(ResourceList);
        if (!Port) return STATUS_INVALID_PARAMETER;
        m_Port = Port; m_Port->AddRef();
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) GetDescription(_Out_ PPCFILTER_DESCRIPTOR *Description) {
        if (!Description) return STATUS_INVALID_PARAMETER;
        *Description = &g_MicWaveFilterDesc;
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) DataRangeIntersection(
        _In_ ULONG PinId, _In_ PKSDATARANGE DataRange, _In_ PKSDATARANGE MatchingDataRange,
        _In_ ULONG OutputBufferLength,
        _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
        _Out_ PULONG ResultantFormatLength
    ) {
        const USHORT width = (USHORT)MatchedWidth(MatchingDataRange);
        if (!width) return STATUS_NO_MATCH;
        const ULONG rate = QCOMAUD_SAMPLE_RATE;
        const USHORT bits = (USHORT)qaud_valid_from_width(width), align = (USHORT)qaud_host_frame(width);
        if (!DataRange || !ResultantFormatLength || PinId != 1U) return STATUS_NOT_IMPLEMENTED;
        if ((!IsEqualGUIDAligned(DataRange->MajorFormat, g_GuidFmtAudio) &&
             !IsEqualGUIDAligned(DataRange->MajorFormat, g_GuidWildcard)) ||
            (!IsEqualGUIDAligned(DataRange->SubFormat, g_GuidSubPcm) &&
             !IsEqualGUIDAligned(DataRange->SubFormat, g_GuidWildcard)) ||
            DataRange->FormatSize < sizeof(KSDATARANGE_AUDIO)) {
            return STATUS_NO_MATCH;
        }
        const KSDATARANGE_AUDIO *ar = (const KSDATARANGE_AUDIO *)DataRange;
        if (ar->MaximumChannels < QCOMAUD_CHANNELS ||
            ar->MinimumBitsPerSample > width ||
            ar->MaximumBitsPerSample < width ||
            ar->MinimumSampleFrequency > rate ||
            ar->MaximumSampleFrequency < rate) {
            return STATUS_NO_MATCH;
        }
        const ULONG needSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
        *ResultantFormatLength = needSize;
        if (OutputBufferLength == 0U) return STATUS_BUFFER_OVERFLOW;
        if (OutputBufferLength < needSize || !ResultantFormat) return STATUS_BUFFER_TOO_SMALL;
        KSDATAFORMAT_WAVEFORMATEXTENSIBLE *out = (KSDATAFORMAT_WAVEFORMATEXTENSIBLE *)ResultantFormat;
        RtlZeroMemory(out, needSize);
        out->DataFormat.FormatSize                     = needSize;
        out->DataFormat.MajorFormat                    = g_GuidFmtAudio;
        out->DataFormat.SubFormat                      = g_GuidSubPcm;
        out->DataFormat.Specifier                      = g_GuidSpecWfx;
        out->DataFormat.SampleSize                     = align;
        out->WaveFormatExt.Format.wFormatTag           = WAVE_FORMAT_EXTENSIBLE;
        out->WaveFormatExt.Format.nChannels            = QCOMAUD_CHANNELS;
        out->WaveFormatExt.Format.nSamplesPerSec       = rate;
        out->WaveFormatExt.Format.wBitsPerSample       = width;
        out->WaveFormatExt.Format.nBlockAlign          = align;
        out->WaveFormatExt.Format.nAvgBytesPerSec      = rate * align;
        out->WaveFormatExt.Format.cbSize               = 22U;
        out->WaveFormatExt.Samples.wValidBitsPerSample = (USHORT)bits;
        out->WaveFormatExt.dwChannelMask               = KSAUDIO_SPEAKER_STEREO;
        out->WaveFormatExt.SubFormat                   = g_GuidSubPcm;
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) GetDeviceDescription(_Out_ PDEVICE_DESCRIPTION DeviceDescription) {
        UNREFERENCED_PARAMETER(DeviceDescription);
        return STATUS_NOT_SUPPORTED;
    }

    STDMETHODIMP_(NTSTATUS) NewStream(
        _Out_ PMINIPORTWAVERTSTREAM *Stream, _In_ PPORTWAVERTSTREAM PortStream,
        _In_ ULONG Pin, _In_ BOOLEAN Capture, _In_ PKSDATAFORMAT DataFormat
    ) {
        if (!Stream || !PortStream || Pin != 1U || !Capture) return STATUS_INVALID_PARAMETER;
        *Stream = NULL;
        CMicWaveRTStream *s = CMicWaveRTStream::Create(m_Hw, PortStream);
        if (!s) return STATUS_INSUFFICIENT_RESOURCES;
        NTSTATUS st = s->SetFormat(DataFormat);
        if (!NT_SUCCESS(st)) { s->Release(); return st; }
        *Stream = s;
        return STATUS_SUCCESS;
    }
};

static NTSTATUS MicTopoPropVolume(_In_ PPCPROPERTY_REQUEST Req) {
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        const ULONG fullSize = sizeof(KSPROPERTY_DESCRIPTION) + sizeof(KSPROPERTY_MEMBERSHEADER) +
                               (QCOMAUD_CHANNELS * sizeof(KSPROPERTY_STEPPING_LONG));
        if (Req->ValueSize == 0U) { Req->ValueSize = fullSize; return STATUS_BUFFER_OVERFLOW; }
        if (Req->ValueSize == sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        if (Req->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION) && Req->Value) {
            PKSPROPERTY_DESCRIPTION desc = (PKSPROPERTY_DESCRIPTION)Req->Value;
            desc->AccessFlags        = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            desc->DescriptionSize    = fullSize;
            desc->PropTypeSet.Set    = g_GuidPropTypeGen;
            desc->PropTypeSet.Id     = VT_I4;
            desc->PropTypeSet.Flags  = 0U;
            desc->MembersListCount   = 1U;
            desc->Reserved           = 0U;
            if (Req->ValueSize >= fullSize) {
                PKSPROPERTY_MEMBERSHEADER mh = (PKSPROPERTY_MEMBERSHEADER)(desc + 1);
                mh->MembersFlags = KSPROPERTY_MEMBER_STEPPEDRANGES;
                mh->MembersSize  = sizeof(KSPROPERTY_STEPPING_LONG);
                mh->MembersCount = QCOMAUD_CHANNELS;
                mh->Flags        = KSPROPERTY_MEMBER_FLAG_BASICSUPPORT_MULTICHANNEL;
                PKSPROPERTY_STEPPING_LONG rng = (PKSPROPERTY_STEPPING_LONG)(mh + 1);
                for (ULONG i = 0U; i < QCOMAUD_CHANNELS; i++) {
                    rng[i].SteppingDelta        = (ULONG)QCOMAUD_MIC_VOL_STEP_DB_FIXED;
                    rng[i].Reserved             = 0U;
                    rng[i].Bounds.SignedMinimum = QCOMAUD_MIC_VOL_MIN_DB_FIXED;
                    rng[i].Bounds.SignedMaximum = QCOMAUD_MIC_VOL_MAX_DB_FIXED;
                }
                Req->ValueSize = fullSize;
            } else {
                Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            }
            return STATUS_SUCCESS;
        }
        Req->ValueSize = fullSize;
        return STATUS_BUFFER_TOO_SMALL;
    }
    LONG ch = (Req->InstanceSize >= sizeof(LONG) && Req->Instance) ? *(PLONG)Req->Instance : -1;
    if (ch < -1 || ch >= (LONG)QCOMAUD_CHANNELS) return STATUS_INVALID_PARAMETER;
    if (Req->ValueSize < sizeof(LONG) || !Req->Value) { Req->ValueSize = sizeof(LONG); return STATUS_BUFFER_TOO_SMALL; }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        *(PLONG)Req->Value = QcomAudHwCapGetVolume(g_Hw, ch);
        Req->ValueSize = sizeof(LONG);
        return STATUS_SUCCESS;
    }
    if (Req->Verb & KSPROPERTY_TYPE_SET) {
        QcomAudHwCapSetVolume(g_Hw, ch, *(PLONG)Req->Value);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS MicTopoPropMute(_In_ PPCPROPERTY_REQUEST Req) {
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize == 0U) { Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION); return STATUS_BUFFER_OVERFLOW; }
        if (Req->ValueSize == sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        if (Req->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION) && Req->Value) {
            PKSPROPERTY_DESCRIPTION desc = (PKSPROPERTY_DESCRIPTION)Req->Value;
            desc->AccessFlags        = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            desc->DescriptionSize    = sizeof(KSPROPERTY_DESCRIPTION);
            desc->PropTypeSet.Set    = g_GuidPropTypeGen;
            desc->PropTypeSet.Id     = VT_BOOL;
            desc->PropTypeSet.Flags  = 0U;
            desc->MembersListCount   = 0U;
            desc->Reserved           = 0U;
            Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            return STATUS_SUCCESS;
        }
        Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
        return STATUS_BUFFER_TOO_SMALL;
    }
    LONG ch = (Req->InstanceSize >= sizeof(LONG) && Req->Instance) ? *(PLONG)Req->Instance : -1;
    if (ch < -1 || ch >= (LONG)QCOMAUD_CHANNELS) return STATUS_INVALID_PARAMETER;
    if (Req->ValueSize < sizeof(BOOL) || !Req->Value) { Req->ValueSize = sizeof(BOOL); return STATUS_BUFFER_TOO_SMALL; }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        *(PBOOL)Req->Value = QcomAudHwCapGetMute(g_Hw, ch) ? TRUE : FALSE;
        Req->ValueSize = sizeof(BOOL);
        return STATUS_SUCCESS;
    }
    if (Req->Verb & KSPROPERTY_TYPE_SET) {
        QcomAudHwCapSetMute(g_Hw, ch, (*(PBOOL)Req->Value != 0) ? TRUE : FALSE);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS MicTopoPropJackDescription(_In_ PPCPROPERTY_REQUEST Req) {
    ULONG pinId = (Req->InstanceSize >= sizeof(ULONG) && Req->Instance) ? *(PULONG)Req->Instance : (ULONG)-1;
    if (pinId != 0U) return STATUS_INVALID_PARAMETER;
    const ULONG needSize = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION);
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize >= sizeof(ULONG) && Req->Value) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        Req->ValueSize = sizeof(ULONG);
        return STATUS_BUFFER_OVERFLOW;
    }
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        if (Req->ValueSize == 0U) { Req->ValueSize = needSize; return STATUS_BUFFER_OVERFLOW; }
        if (Req->ValueSize < needSize || !Req->Value) { Req->ValueSize = needSize; return STATUS_BUFFER_TOO_SMALL; }
        PKSMULTIPLE_ITEM mi = (PKSMULTIPLE_ITEM)Req->Value;
        mi->Size = needSize; mi->Count = 1U;
        PKSJACK_DESCRIPTION jd = (PKSJACK_DESCRIPTION)(mi + 1);
        jd->ChannelMapping = KSAUDIO_SPEAKER_STEREO;
        jd->Color          = 0U;
        jd->ConnectionType = eConnTypeAtapiInternal;
        jd->GeoLocation    = eGeoLocTop;
        jd->GenLocation    = eGenLocPrimaryBox;
        jd->PortConnection = ePortConnIntegratedDevice;
        jd->IsConnected    = TRUE;
        Req->ValueSize     = needSize;
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static const PCPROPERTY_ITEM g_MicTopoVolProps[] = {
    { &g_GuidPropAudio, KSPROPERTY_AUDIO_VOLUMELEVEL, PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT, MicTopoPropVolume },
    { &g_GuidPropAudio, KSPROPERTY_AUDIO_CPU_RESOURCES, PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT, TopoPropCpuResources }
};
static const PCAUTOMATION_TABLE g_MicTopoVolAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_MicTopoVolProps), g_MicTopoVolProps, 0, 0, NULL, 0, 0, NULL, 0
};
static const PCPROPERTY_ITEM g_MicTopoMuteProps[] = {
    { &g_GuidPropAudio, KSPROPERTY_AUDIO_MUTE, PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT, MicTopoPropMute },
    { &g_GuidPropAudio, KSPROPERTY_AUDIO_CPU_RESOURCES, PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT, TopoPropCpuResources }
};
static const PCAUTOMATION_TABLE g_MicTopoMuteAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_MicTopoMuteProps), g_MicTopoMuteProps, 0, 0, NULL, 0, 0, NULL, 0
};
static const PCPROPERTY_ITEM g_MicTopoFilterProps[] = {
    { &g_GuidPropJack, KSPROPERTY_JACK_DESCRIPTION, PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT, MicTopoPropJackDescription }
};
static const PCAUTOMATION_TABLE g_MicTopoFilterAuto = {
    sizeof(PCPROPERTY_ITEM), RTL_NUMBER_OF(g_MicTopoFilterProps), g_MicTopoFilterProps, 0, 0, NULL, 0, 0, NULL, 0
};

static const PCPIN_DESCRIPTOR g_MicTopoPins[] = {
    /* Pin 0: Physical Internal Microphone Input */
    {
        0, 0, 0, NULL,
        {
            0, NULL, 0, NULL,
            RTL_NUMBER_OF(g_AnalogBridgeRanges), g_AnalogBridgeRanges,
            KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE,
            &g_GuidNodeMicrophone, NULL, 0
        }
    },
    /* Pin 1: Bridge Out -> WaveMic Pin 0 */
    {
        0, 0, 0, NULL,
        {
            0, NULL, 0, NULL,
            RTL_NUMBER_OF(g_AnalogBridgeRanges), g_AnalogBridgeRanges,
            KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE,
            &g_GuidCatAudio, NULL, 0
        }
    }
};

static const PCNODE_DESCRIPTOR g_MicTopoNodes[] = {
    { 0, &g_MicTopoVolAuto,  &g_GuidNodeVolume, NULL },
    { 0, &g_MicTopoMuteAuto, &g_GuidNodeMute,   NULL }
};

static PCFILTER_DESCRIPTOR g_MicTopoFilterDesc = {
    0, &g_MicTopoFilterAuto,
    sizeof(PCPIN_DESCRIPTOR), RTL_NUMBER_OF(g_MicTopoPins), g_MicTopoPins,
    sizeof(PCNODE_DESCRIPTOR), RTL_NUMBER_OF(g_MicTopoNodes), g_MicTopoNodes,
    RTL_NUMBER_OF(g_TopoConnections), g_TopoConnections,
    RTL_NUMBER_OF(g_TopoCategories), g_TopoCategories
};

class CMicTopologyMiniport : public CUnknownBase<CMicTopologyMiniport, IMiniportTopology> {
private:
    PPORTTOPOLOGY m_Port;
public:
    CMicTopologyMiniport() : m_Port(NULL) {}
    ~CMicTopologyMiniport() { if (m_Port) { m_Port->Release(); m_Port = NULL; } }
    bool MatchesIID(REFIID iid) const {
        return IsEqualGUIDAligned(iid, IID_IMiniport) || IsEqualGUIDAligned(iid, IID_IMiniportTopology);
    }
    STDMETHODIMP_(NTSTATUS) Init(_In_ PUNKNOWN UnknownAdapter, _In_ PRESOURCELIST ResourceList, _In_ PPORTTOPOLOGY Port) {
        UNREFERENCED_PARAMETER(UnknownAdapter); UNREFERENCED_PARAMETER(ResourceList);
        if (!Port) return STATUS_INVALID_PARAMETER;
        m_Port = Port; m_Port->AddRef();
        return STATUS_SUCCESS;
    }
    STDMETHODIMP_(NTSTATUS) GetDescription(_Out_ PPCFILTER_DESCRIPTOR *Description) {
        if (!Description) return STATUS_INVALID_PARAMETER;
        *Description = &g_MicTopoFilterDesc;
        return STATUS_SUCCESS;
    }
    STDMETHODIMP_(NTSTATUS) DataRangeIntersection(
        _In_ ULONG PinId, _In_ PKSDATARANGE DataRange, _In_ PKSDATARANGE MatchingDataRange,
        _In_ ULONG OutputBufferLength, _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
        _Out_ PULONG ResultantFormatLength
    ) {
        UNREFERENCED_PARAMETER(PinId); UNREFERENCED_PARAMETER(DataRange); UNREFERENCED_PARAMETER(MatchingDataRange);
        UNREFERENCED_PARAMETER(OutputBufferLength); UNREFERENCED_PARAMETER(ResultantFormat); UNREFERENCED_PARAMETER(ResultantFormatLength);
        return STATUS_NOT_IMPLEMENTED;
    }
};

/* ============================================================================
 * Adapter StartDevice, AddDevice, PnP Cleanup, and DriverEntry
 * ========================================================================== */
static NTSTATUS QcomAudioStartDevice(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp,
    _In_ PRESOURCELIST  ResourceList
) {
    UNREFERENCED_PARAMETER(Irp);
    NTSTATUS st = STATUS_SUCCESS;

    if (!g_Hw) {
        st = QcomAudHwCreate(&g_Hw);
        if (!NT_SUCCESS(st)) {
            return st;
        }
    }

    /* Optional SM8550 IPCC LPASS GLink+SMP2P hardware interrupt (GSIV 0x105) if exposed by ACPI AUD0 */
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR irqDesc =
            ResourceList ? ResourceList->FindTranslatedEntry(CmResourceTypeInterrupt, 0) : NULL;
        (void)QcomAudHwAttachIpccIrq(g_Hw, irqDesc);
    }

    PPORT pWavePort    = NULL;
    PPORT pTopoPort    = NULL;
    PPORT pDpWavePort  = NULL;
    PPORT pDpTopoPort  = NULL;
    PPORT pMicWavePort = NULL;
    PPORT pMicTopoPort = NULL;
    CSHENGWaveRTMiniport   *pWaveMini    = NULL;
    CSHENGTopologyMiniport *pTopoMini    = NULL;
    CDpWaveRTMiniport      *pDpWaveMini  = NULL;
    CDpTopologyMiniport    *pDpTopoMini  = NULL;
    CMicWaveRTMiniport     *pMicWaveMini = NULL;
    CMicTopologyMiniport   *pMicTopoMini = NULL;

    /* 1. Built-in 6-Speaker AudioReach WaveRT subdevice ("WaveSpeaker") */
    st = PcNewPort(&pWavePort, CLSID_PortWaveRT);
    if (!NT_SUCCESS(st)) goto cleanup;
    pWaveMini = CSHENGWaveRTMiniport::Create(g_Hw);
    if (!pWaveMini) { st = STATUS_INSUFFICIENT_RESOURCES; goto cleanup; }
    st = pWavePort->Init(DeviceObject, Irp, pWaveMini, NULL, ResourceList);
    if (!NT_SUCCESS(st)) goto cleanup;
    st = PcRegisterSubdevice(DeviceObject, L"WaveSpeaker", pWavePort);
    if (!NT_SUCCESS(st)) goto cleanup;

    /* 2. Built-in 6-Speaker Topology subdevice ("TopoSpeaker") */
    st = PcNewPort(&pTopoPort, CLSID_PortTopology);
    if (!NT_SUCCESS(st)) goto cleanup;
    pTopoMini = CSHENGTopologyMiniport::Create();
    if (!pTopoMini) { st = STATUS_INSUFFICIENT_RESOURCES; goto cleanup; }
    st = pTopoPort->Init(DeviceObject, Irp, pTopoMini, NULL, ResourceList);
    if (!NT_SUCCESS(st)) goto cleanup;
    st = PcRegisterSubdevice(DeviceObject, L"TopoSpeaker", pTopoPort);
    if (!NT_SUCCESS(st)) goto cleanup;

    /* 3. Physical connection: WaveSpeaker Pin 1 -> TopoSpeaker Pin 0 */
    st = PcRegisterPhysicalConnection(DeviceObject, pWavePort, 1U, pTopoPort, 0U);
    if (!NT_SUCCESS(st)) goto cleanup;

    /* 4. DisplayPort Audio (SM8550 DP0) WaveRT subdevice ("WaveDP") */
    st = PcNewPort(&pDpWavePort, CLSID_PortWaveRT);
    if (!NT_SUCCESS(st)) goto cleanup;
    pDpWaveMini = CDpWaveRTMiniport::Create();
    if (!pDpWaveMini) { st = STATUS_INSUFFICIENT_RESOURCES; goto cleanup; }
    st = pDpWavePort->Init(DeviceObject, Irp, pDpWaveMini, NULL, ResourceList);
    if (!NT_SUCCESS(st)) goto cleanup;
    st = PcRegisterSubdevice(DeviceObject, L"WaveDP", pDpWavePort);
    if (!NT_SUCCESS(st)) goto cleanup;

    /* 5. DisplayPort Audio (SM8550 DP0) Topology subdevice ("TopoDP") */
    st = PcNewPort(&pDpTopoPort, CLSID_PortTopology);
    if (!NT_SUCCESS(st)) goto cleanup;
    pDpTopoMini = CDpTopologyMiniport::Create();
    if (!pDpTopoMini) { st = STATUS_INSUFFICIENT_RESOURCES; goto cleanup; }
    st = pDpTopoPort->Init(DeviceObject, Irp, pDpTopoMini, NULL, ResourceList);
    if (!NT_SUCCESS(st)) goto cleanup;
    st = PcRegisterSubdevice(DeviceObject, L"TopoDP", pDpTopoPort);
    if (!NT_SUCCESS(st)) goto cleanup;

    /* 6. Physical connection: WaveDP Pin 1 -> TopoDP Pin 0 */
    st = PcRegisterPhysicalConnection(DeviceObject, pDpWavePort, 1U, pDpTopoPort, 0U);
    if (!NT_SUCCESS(st)) goto cleanup;

    /* 7. Internal Stereo Microphone (WCD9380 + SoundWire TX + TX_CODEC_DMA_TX_3) WaveRT ("WaveMic") */
    st = PcNewPort(&pMicWavePort, CLSID_PortWaveRT);
    if (!NT_SUCCESS(st)) goto cleanup;
    pMicWaveMini = CMicWaveRTMiniport::Create(g_Hw);
    if (!pMicWaveMini) { st = STATUS_INSUFFICIENT_RESOURCES; goto cleanup; }
    st = pMicWavePort->Init(DeviceObject, Irp, pMicWaveMini, NULL, ResourceList);
    if (!NT_SUCCESS(st)) goto cleanup;
    st = PcRegisterSubdevice(DeviceObject, L"WaveMic", pMicWavePort);
    if (!NT_SUCCESS(st)) goto cleanup;

    /* 8. Internal Stereo Microphone Topology ("TopoMic") */
    st = PcNewPort(&pMicTopoPort, CLSID_PortTopology);
    if (!NT_SUCCESS(st)) goto cleanup;
    pMicTopoMini = CMicTopologyMiniport::Create();
    if (!pMicTopoMini) { st = STATUS_INSUFFICIENT_RESOURCES; goto cleanup; }
    st = pMicTopoPort->Init(DeviceObject, Irp, pMicTopoMini, NULL, ResourceList);
    if (!NT_SUCCESS(st)) goto cleanup;
    st = PcRegisterSubdevice(DeviceObject, L"TopoMic", pMicTopoPort);
    if (!NT_SUCCESS(st)) goto cleanup;

    /* 9. Physical connection (Capture): TopoMic Pin 1 -> WaveMic Pin 0 */
    st = PcRegisterPhysicalConnection(DeviceObject, pMicTopoPort, 1U, pMicWavePort, 0U);
    if (!NT_SUCCESS(st)) goto cleanup;

    QcomAudLogFmt("[DRV] StartDevice registered WaveSpeaker+TopoSpeaker, WaveDP+TopoDP, AND WaveMic+TopoMic OK!\r\n");
    QcomAudLogFlush();

cleanup:
    if (pMicTopoMini) pMicTopoMini->Release();
    if (pMicWaveMini) pMicWaveMini->Release();
    if (pMicTopoPort) pMicTopoPort->Release();
    if (pMicWavePort) pMicWavePort->Release();
    if (pDpTopoMini) pDpTopoMini->Release();
    if (pDpWaveMini) pDpWaveMini->Release();
    if (pDpTopoPort) pDpTopoPort->Release();
    if (pDpWavePort) pDpWavePort->Release();
    if (pTopoMini)   pTopoMini->Release();
    if (pWaveMini)   pWaveMini->Release();
    if (pTopoPort)   pTopoPort->Release();
    if (pWavePort)   pWavePort->Release();
    if (!NT_SUCCESS(st)) {
        QcomAudLogFmt("[DRV] StartDevice failed st=0x%08x\r\n", st);
        QcomAudLogFlush();
    }
    return st;
}

static NTSTATUS QcomAudioAddDevice(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PDEVICE_OBJECT PhysicalDeviceObject
) {
    return PcAddAdapterDevice(DriverObject, PhysicalDeviceObject, QcomAudioStartDevice, 8U, 0U);
}

static NTSTATUS QcomAudioCreateCloseDispatch(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp
) {
    PIO_STACK_LOCATION isl = IoGetCurrentIrpStackLocation(Irp);
    if (g_EqCtlDev && DeviceObject == g_EqCtlDev) {
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }
    UCHAR mj = isl ? isl->MajorFunction : IRP_MJ_CREATE;
    PDRIVER_DISPATCH next = NULL;
    if (mj == IRP_MJ_CREATE)       next = g_PcCreateDispatch;
    else if (mj == IRP_MJ_CLOSE)   next = g_PcCloseDispatch;
    else if (mj == IRP_MJ_CLEANUP) next = g_PcCleanupDispatch;
    return next ? next(DeviceObject, Irp) : PcDispatchIrp(DeviceObject, Irp);
}

static NTSTATUS QcomAudioDeviceControlDispatch(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp
) {
    if (!g_EqCtlDev || DeviceObject != g_EqCtlDev) {
        return g_PcDevCtlDispatch ? g_PcDevCtlDispatch(DeviceObject, Irp) : PcDispatchIrp(DeviceObject, Irp);
    }

    PIO_STACK_LOCATION isl = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = isl ? isl->Parameters.DeviceIoControl.IoControlCode : 0U;
    ULONG inLen = isl ? isl->Parameters.DeviceIoControl.InputBufferLength : 0U;
    ULONG outLen = isl ? isl->Parameters.DeviceIoControl.OutputBufferLength : 0U;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (!g_Hw) {
        st = STATUS_DEVICE_NOT_READY;
    } else if (code == IOCTL_WINSHENG_AUD_GET_EQ) {
        if (!buf || outLen < sizeof(QCOMAUD_SPK_EQ_BLOB)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            st = QcomAudHwGetSpeakerEq(g_Hw, (QCOMAUD_SPK_EQ_BLOB *)buf);
            if (NT_SUCCESS(st)) info = sizeof(QCOMAUD_SPK_EQ_BLOB);
        }
    } else if (code == IOCTL_WINSHENG_AUD_SET_EQ) {
        if (!buf || inLen < sizeof(QCOMAUD_SPK_EQ_BLOB)) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            st = QcomAudHwSetSpeakerEq(g_Hw, (const QCOMAUD_SPK_EQ_BLOB *)buf);
            if (NT_SUCCESS(st) && outLen >= sizeof(QCOMAUD_SPK_EQ_BLOB)) {
                (void)QcomAudHwGetSpeakerEq(g_Hw, (QCOMAUD_SPK_EQ_BLOB *)buf);
                info = sizeof(QCOMAUD_SPK_EQ_BLOB);
            }
        }
    } else if (code == IOCTL_WINSHENG_AUD_RESET_EQ) {
        QCOMAUD_SPK_EQ_BLOB *outPtr = (buf && outLen >= sizeof(QCOMAUD_SPK_EQ_BLOB))
                                    ? (QCOMAUD_SPK_EQ_BLOB *)buf : NULL;
        st = QcomAudHwResetSpeakerEq(g_Hw, outPtr);
        if (NT_SUCCESS(st) && outPtr) info = sizeof(QCOMAUD_SPK_EQ_BLOB);
    } else if (code == IOCTL_WINSHENG_AUD_GET_VOL) {
        if (!buf || outLen < sizeof(LONG)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            LONG vL = QcomAudHwGetVolume(g_Hw, 0);
            LONG vR = QcomAudHwGetVolume(g_Hw, 1);
            *(PLONG)buf = (LONG)(((LONGLONG)vL + (LONGLONG)vR) / 2LL);
            info = sizeof(LONG);
            st = STATUS_SUCCESS;
        }
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static VOID QcomAudioCreateEqCtlDev(_In_ PDRIVER_OBJECT DriverObject) {
    if (g_EqCtlDev) return;
    UNICODE_STRING devName, dosName;
    RtlInitUnicodeString(&devName, L"\\Device\\WinShengAudioEq");
    RtlInitUnicodeString(&dosName, L"\\DosDevices\\WinShengAudioEq");
    PDEVICE_OBJECT dev = NULL;
    NTSTATUS st = IoCreateDevice(DriverObject, 0U, &devName, FILE_DEVICE_UNKNOWN, 0U, FALSE, &dev);
    if (!NT_SUCCESS(st) || !dev) {
        return;
    }
    dev->Flags |= DO_BUFFERED_IO;
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    st = IoCreateSymbolicLink(&dosName, &devName);
    if (!NT_SUCCESS(st)) {
        IoDeleteDevice(dev);
        return;
    }
    g_EqCtlDev = dev;
}

static VOID QcomAudioDestroyEqCtlDev(VOID) {
    if (!g_EqCtlDev) return;
    UNICODE_STRING dosName;
    RtlInitUnicodeString(&dosName, L"\\DosDevices\\WinShengAudioEq");
    (void)IoDeleteSymbolicLink(&dosName);
    IoDeleteDevice(g_EqCtlDev);
    g_EqCtlDev = NULL;
}

static NTSTATUS QcomAudioPnpDispatch(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp
) {
    if (g_EqCtlDev && DeviceObject == g_EqCtlDev) {
        Irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_NOT_SUPPORTED;
    }
    PIO_STACK_LOCATION isl = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = isl ? isl->MinorFunction : 0U;
    NTSTATUS st = g_PcPnpDispatch ? g_PcPnpDispatch(DeviceObject, Irp) : PcDispatchIrp(DeviceObject, Irp);
    if (minor == IRP_MN_REMOVE_DEVICE && g_Hw) {
        QcomAudHwDestroy(g_Hw);
        g_Hw = NULL;
    }
    return st;
}

static VOID QcomAudioUnload(_In_ PDRIVER_OBJECT DriverObject) {
    QcomAudioDestroyEqCtlDev();
    if (g_Hw) {
        QcomAudHwDestroy(g_Hw);
        g_Hw = NULL;
    }
    if (g_PcUnload) {
        g_PcUnload(DriverObject);
    }
}

extern "C" NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
) {
    NTSTATUS st = PcInitializeAdapterDriver(DriverObject, RegistryPath, QcomAudioAddDevice);
    if (NT_SUCCESS(st)) {
        g_PcPnpDispatch     = DriverObject->MajorFunction[IRP_MJ_PNP];
        g_PcCreateDispatch  = DriverObject->MajorFunction[IRP_MJ_CREATE];
        g_PcCloseDispatch   = DriverObject->MajorFunction[IRP_MJ_CLOSE];
        g_PcCleanupDispatch = DriverObject->MajorFunction[IRP_MJ_CLEANUP];
        g_PcDevCtlDispatch  = DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL];
        DriverObject->MajorFunction[IRP_MJ_PNP]            = QcomAudioPnpDispatch;
        DriverObject->MajorFunction[IRP_MJ_CREATE]         = QcomAudioCreateCloseDispatch;
        DriverObject->MajorFunction[IRP_MJ_CLOSE]          = QcomAudioCreateCloseDispatch;
        DriverObject->MajorFunction[IRP_MJ_CLEANUP]        = QcomAudioCreateCloseDispatch;
        DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = QcomAudioDeviceControlDispatch;
        g_PcUnload = DriverObject->DriverUnload;
        DriverObject->DriverUnload = QcomAudioUnload;
        QcomAudioCreateEqCtlDev(DriverObject);
    }
    return st;
}
