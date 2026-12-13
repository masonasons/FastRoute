#include "audio.h"
#include "util.h"
#include "../plugins/plugins.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

// ---------------------------------------------------------------------------
// An external plugin as an effect block
//
// The plugin layer knows nothing about FastRoute's graph and the graph knows
// nothing about CLAP or VST3; this is the one file that knows both. All it
// really does is own an instance, hand it buffers, and push the block's stored
// parameter values into it.
//
// A plugin that will not load leaves the block silent-but-transparent rather
// than stopping the session. Someone whose reverb has been uninstalled still
// wants the rest of their routing to run, and the error log says what happened.
//
// A plugin that hands back NaN or infinity is treated the same way, buffer by
// buffer: one non-finite sample poisons every filter and meter downstream of
// it for as long as it is in the bus, so a buffer that comes back with one is
// replaced by the audio that went in, and the error log says so once.
// ---------------------------------------------------------------------------

namespace {

class PluginFx : public Effect
{
public:
    bool Start(int rate, std::wstring* err) override
    {
        (void)err;
        m_rate = rate;
        // The dry copy that NaN protection falls back on, sized once here so
        // the audio thread never allocates.
        m_dry.assign((size_t)kMaxRenderBlock * kChannels, 0.0f);
        return true;      // the plugin is loaded by Configure, which knows which
    }

    void Configure(const Block& b) override
    {
        const bool changed = !m_plugin ||
                             b.plugPath != m_path || b.plugUid != m_uid;
        if (changed)
        {
            m_plugin.reset();
            m_path = b.plugPath;
            m_uid = b.plugUid;

            if (m_path.empty()) return;

            // 2 is an Audio Unit, which only the macOS build writes - a
            // session exported there and imported here. Said as what it is,
            // rather than handing a .component bundle to the CLAP loader and
            // reporting whatever that made of it.
            if (b.plugFormat != 0 && b.plugFormat != 1)
            {
                LogError(FormatW(L"%s is an Audio Unit, which is a macOS plugin "
                                 L"format, so that block is doing nothing here. "
                                 L"Replace it with a CLAP or VST3 plugin.",
                                 b.plugName.empty() ? b.plugPath.c_str()
                                                    : b.plugName.c_str()));
                return;
            }

            PluginDesc d;
            d.format = b.plugFormat == 1 ? PlugFormat::Vst3 : PlugFormat::Clap;
            d.path = b.plugPath;
            d.uid = b.plugUid;
            d.name = b.plugName;

            std::wstring why;
            m_plugin = LoadPlugin(d, &why);
            if (!m_plugin)
            {
                LogError(FormatW(L"%s could not be loaded, so that block is doing "
                                 L"nothing. %s",
                                 b.plugName.empty() ? b.plugPath.c_str() : b.plugName.c_str(),
                                 why.c_str()));
                return;
            }
            if (!m_plugin->Start(m_rate, kMaxRenderBlock, &why))
            {
                LogError(FormatW(L"%s would not start, so that block is doing "
                                 L"nothing. %s", d.name.c_str(), why.c_str()));
                m_plugin.reset();
                return;
            }
        }

        if (!m_plugin) return;
        for (const auto& kv : b.plugParams) m_plugin->SetParam(kv.first, kv.second);
    }

    void Process(float* buf, size_t frames) override
    {
        if (!m_plugin) return;
        const float wet = m_wet.load();

        // A plugin with latency cannot be crossfaded against the dry signal
        // without the two drifting apart, so mix is all or nothing here: it is
        // the bypass the engine uses when a block is switched off, and a
        // half-mixed plugin is not something the UI offers.
        if (wet <= 0.0f) return;

        // In pieces no longer than the dry copy, which is kMaxRenderBlock -
        // all the engine ever hands over, but a caller that hands more is
        // still served.
        const size_t chunk = m_dry.size() / kChannels;
        if (chunk == 0) { m_plugin->Process(buf, frames); return; }
        for (size_t done = 0; done < frames; )
        {
            const size_t n = (std::min)(frames - done, chunk);
            float* p = buf + done * kChannels;
            std::copy(p, p + n * kChannels, m_dry.begin());
            m_plugin->Process(p, n);
            bool finite = true;
            for (size_t i = 0; i < n * kChannels; ++i)
                if (!std::isfinite(p[i])) { finite = false; break; }
            if (!finite)
            {
                std::copy(m_dry.begin(), m_dry.begin() + (ptrdiff_t)(n * kChannels), p);
                m_badBuffers.fetch_add(1, std::memory_order_relaxed);
            }
            done += n;
        }
    }

    // Reports, from the UI thread, what the audio thread could not: that the
    // plugin has been handing back invalid samples.
    std::wstring StatusText() override
    {
        const unsigned bad = m_badBuffers.load(std::memory_order_relaxed);
        if (bad == 0) return std::wstring();
        if (!m_nanLogged && m_plugin)
        {
            m_nanLogged = true;
            LogError(FormatW(L"%s returned invalid audio (NaN or infinity). Those "
                             L"buffers were passed through unprocessed instead.",
                             m_plugin->Desc().name.c_str()));
        }
        return FormatW(L"%u buffer%s of invalid audio from the plugin replaced",
                       bad, bad == 1 ? L"" : L"s");
    }

    int LatencyFrames() const override
    {
        return m_plugin ? m_plugin->LatencyFrames() : 0;
    }

    PluginInstance* Instance() { return m_plugin.get(); }

private:
    std::unique_ptr<PluginInstance> m_plugin;
    std::wstring m_path, m_uid;
    int m_rate = kDefaultRate;
    std::vector<float> m_dry;
    std::atomic<unsigned> m_badBuffers{ 0 };
    bool m_nanLogged = false;
};

}   // namespace

std::unique_ptr<Effect> MakePluginEffect()
{
    return std::unique_ptr<Effect>(new PluginFx());
}
