// SPDX-License-Identifier: GPL-2.0-only
namespace NekoDrop.Service;

/// <summary>What the service knows when it starts a card's radio daemon.</summary>
/// <param name="Profile">the card (CardCatalog): IDs, capabilities, and RadioFamily when chosen by hand</param>
/// <param name="Channel">the AWDL channel to start on (6, 44 or 149)</param>
/// <param name="Kernel">nekodrop-wlan.sys owns the card (Intel only)</param>
/// <param name="Country">two letters learned from a peer or a network, "" if none</param>
/// <param name="StaConf">the Wi-Fi station's config file (Concurrent mode), or null</param>
/// <param name="Aggregate">A-MPDU sending (always true from the service since 0.1.35; the radio
/// skips it by itself without DMA room for the extra ring)</param>
/// <param name="FastUnlock">experimental fast passive-channel unlock is on in the settings</param>
/// <param name="CoexPlan">experimental coexistence plan (router entries in the AWDL schedule) is on</param>
/// <param name="BtCoexBalanced">balanced Bluetooth coexistence (always true from the service since
/// 0.1.37: AX200 and AX211 data, nobody worse; Intel only, not on the kernel path)</param>
public sealed record RadioStart(AdapterProfile Profile, int Channel, bool Kernel, string Country, string? StaConf,
                                bool Aggregate, bool FastUnlock, bool CoexPlan = false, bool BtCoexBalanced = false,
                                bool HighThroughput = false)
{
    /// <summary>20 MHz on 2.4 GHz, 80 MHz on 5 GHz.</summary>
    public int Width { get; init; } = Channel <= 14 ? 20 : 80;
}

/// <summary>
/// One user-mode radio daemon: how the service starts it. Every daemon speaks
/// winawdl's radio pipe (\\.\pipe\winawdl-radio, radio_link.h) to awdld, and
/// talks to the card through the register proxy (driver/regproxy), so the rest
/// of the service is the same for every card. Adding a card family:
/// docs/ADDING-A-CARD.md.
/// </summary>
public interface IRadioBackend
{
    RadioBackendKind Kind { get; }
    /// <summary>The experimental options (Settings, "Experimental") this card's radio, or the
    /// awdld beside it, acts on. The settings page greys out the others.</summary>
    RadioOptions Supported(AdapterProfile profile);
    /// <summary>The daemon's file name in the install folder's radio\ directory.</summary>
    string ExeName { get; }
    /// <summary>Its command line. Pass only options this daemon accepts: unknown ones make winawdl's exit with status 2.</summary>
    IReadOnlyList<string> BuildArgs(RadioStart s);
}

/// <summary>The experimental Settings options that depend on what the card's radio can do.</summary>
[Flags]
public enum RadioOptions
{
    None = 0,
    /// <summary>radio --fast-unlock</summary>
    FastUnlock = 1,
    /// <summary>radio --coex-plan</summary>
    CoexPlan = 2,
    /// <summary>radio --he80 and awdld -H -M 1500</summary>
    HighThroughput = 4,
    /// <summary>sta.conf ba=1 (Intel only; the MediaTek stations always have it) and tap_writers=2 (every station)</summary>
    DataPlaneAccel = 8,
    /// <summary>sta.conf he=1 (Intel station only; the MediaTek stations are not Wi-Fi 6 capable)</summary>
    StationWifi6 = 16,
}

/// <summary>The backends the service can start, by kind.</summary>
public static class RadioBackends
{
    static readonly Dictionary<RadioBackendKind, IRadioBackend> All = new IRadioBackend[]
    {
        new IwxRadioBackend(),
        new DevourerRadioBackend(),
        new Rtw89RadioBackend(),
        new Mt76RadioBackend(),
        new MtkRadioBackend(),
    }.ToDictionary(b => b.Kind);

    public static IRadioBackend Get(RadioBackendKind kind) =>
        All.TryGetValue(kind, out var b) ? b : throw new NotSupportedException($"no radio backend for {kind}");

    public static IEnumerable<IRadioBackend> Registered => All.Values;
}

/// <summary>
/// Intel 22000 / AX210 families: nekodrop-radio.exe (iwxradio, ported from
/// ForbiddenItlwm). Station, A-MPDU, kernel driver; faster sending (64 frames
/// in flight) always on since 0.1.25; --family when the model was chosen by hand.
/// </summary>
public sealed class IwxRadioBackend : IRadioBackend
{
    public RadioBackendKind Kind => RadioBackendKind.Iwx;
    public string ExeName => "nekodrop-radio.exe";

    /// <summary>The station options need Concurrent (the radio runs the station); the high-throughput
    /// mode needs A-MPDU sending, which the Bz/MLD cards (BE200, BE201) do not have.</summary>
    public RadioOptions Supported(AdapterProfile profile)
    {
        var caps = profile.Capabilities;
        var options = RadioOptions.None;
        if (caps.SupportsConcurrentWifi)
            options |= RadioOptions.FastUnlock | RadioOptions.CoexPlan | RadioOptions.DataPlaneAccel | RadioOptions.StationWifi6;
        if (caps.SupportsAggregate) options |= RadioOptions.HighThroughput;
        return options;
    }

    public IReadOnlyList<string> BuildArgs(RadioStart s)
    {
        var args = new List<string> { s.Channel.ToString(), "--width", s.Width.ToString() };
        if (s.Kernel) args.Add("--kernel");
        if (!string.IsNullOrEmpty(s.Country)) args.AddRange(["--country", s.Country]);
        if (s.StaConf is not null) args.AddRange(["--sta-config", s.StaConf]);
        var caps = s.Profile.Capabilities;
        if (!s.Kernel && caps.SupportsFastSend) args.AddRange(["--tx-window", "64"]);
        if (s.Aggregate && !s.Kernel && caps.SupportsAggregate) args.Add("--aggregate");
        // The firmware scan and country notice it needs are the user-mode Intel radio's,
        // the radio that also runs the Wi-Fi station; not with nekodrop-wlan.sys.
        if (s.FastUnlock && !s.Kernel && Supported(s.Profile).HasFlag(RadioOptions.FastUnlock)) args.Add("--fast-unlock");
        // Only the user-mode Intel radio runs the station whose channel the plan names.
        if (s.CoexPlan && !s.Kernel && Supported(s.Profile).HasFlag(RadioOptions.CoexPlan)) args.Add("--coex-plan");
        // Balanced Wi-Fi/Bluetooth arbitration in the firmware the user-mode radio boots;
        // nekodrop-wlan.sys keeps its own.
        if (s.BtCoexBalanced && !s.Kernel) args.AddRange(["--bt-coex", "1"]);
        if (s.HighThroughput && !s.Kernel && Supported(s.Profile).HasFlag(RadioOptions.HighThroughput)) args.Add("--he80");
        if (!s.Kernel && s.Profile.RadioFamily is { Length: > 0 } family) args.AddRange(["--family", family]);
        return args;
    }
}

/// <summary>
/// Realtek RTL8852CE / RTL8852BE: winawdl's radio (winawdl_radio.exe on raph559/devourer's
/// Windows PCIe backend), shipped as nekodrop-radio-rtl.exe. The RTL8852CE is monitor and
/// inject only, no station, so CardCatalog runs it on demand and its command line never
/// changes; the RTL8852BE (rtlradio/) runs a 5 GHz Wi-Fi station beside AWDL and takes
/// --sta-config in Concurrent mode.
/// </summary>
public sealed class DevourerRadioBackend : IRadioBackend
{
    public RadioBackendKind Kind => RadioBackendKind.Devourer;
    public string ExeName => "nekodrop-radio-rtl.exe";

    /// <summary>Only awdld's side of the high-throughput mode reaches these cards. The
    /// RTL8852BE station gets no data-plane acceleration switch: KestrelFw::fw_ba_cam() is
    /// 8852C only, so RX Block Ack stays off on the 8852B
    /// (docs/RTL8852BE-CONCURRENT-DESIGN.md).</summary>
    public RadioOptions Supported(AdapterProfile profile) => RadioOptions.HighThroughput;

    public IReadOnlyList<string> BuildArgs(RadioStart s)
    {
        var args = new List<string> { s.Channel.ToString(), "--width", s.Width.ToString() };
        // Concurrent mode: the station's config (ssid, channel, TAP, key). A card whose radio
        // has no station (RTL8852CE) never gets it, whatever the caller passes, so its
        // command line stays exactly what it was.
        if (s.StaConf is not null && s.Profile.Capabilities.SupportsConcurrentWifi)
            args.AddRange(["--sta-config", s.StaConf]);
        return args;
    }
}

/// <summary>
/// Realtek RTL8922AE: nekodrop-radio-rtw89.exe (rtw89radio/). Monitor and inject
/// only (no station, so CardCatalog runs it on demand), taking --country when known.
/// </summary>
public sealed class Rtw89RadioBackend : IRadioBackend
{
    public RadioBackendKind Kind => RadioBackendKind.Rtw89;
    public string ExeName => "nekodrop-radio-rtw89.exe";

    /// <summary>Only awdld's side of the high-throughput mode reaches this card.</summary>
    public RadioOptions Supported(AdapterProfile profile) => RadioOptions.HighThroughput;

    public IReadOnlyList<string> BuildArgs(RadioStart s)
    {
        var args = new List<string> { s.Channel.ToString(), "--width", s.Width.ToString() };
        if (s.Country is { Length: 2 } c && c != "ZZ" && c != "00") args.AddRange(["--country", c]);
        return args;
    }
}

/// <summary>
/// MediaTek MT7902: nekodrop-radio-mt.exe (mtradio/, ported from Linux mt76).
/// Takes the country for the firmware's channel domain and, in Concurrent
/// mode, the station config: its host-side station joins 5 GHz networks and
/// shares the card's one channel with AWDL. None of the Intel-only options.
/// </summary>
public sealed class Mt76RadioBackend : IRadioBackend
{
    public RadioBackendKind Kind => RadioBackendKind.Mt76;
    public string ExeName => "nekodrop-radio-mt.exe";

    /// <summary>The MT7925 takes --he80; the MT7902's awdld takes the high-throughput flags alone.
    /// The station writes its TAP frames on the threads sta.conf asks for.</summary>
    public RadioOptions Supported(AdapterProfile profile) =>
        RadioOptions.HighThroughput | (profile.Capabilities.SupportsConcurrentWifi ? RadioOptions.DataPlaneAccel : RadioOptions.None);

    /// <summary>The MT7925, under MediaTek's ID or AMD's RZ717 one (#195).</summary>
    internal static bool IsMt7925(AdapterProfile profile) => profile is { VendorId: "14C3", DeviceId: "7925" or "0717" };

    static readonly HashSet<string> Unii3Regions = new(StringComparer.OrdinalIgnoreCase)
    {
        "TW", "CN", "HK", "MO", "US", "CA", "MX", "BR", "AR", "CL", "CO", "PE",
        "KR", "SG", "MY", "TH", "VN", "PH", "ID", "IN", "AU", "NZ",
    };

    static int Default5GhzSocialChannel(string? country)
    {
        var cc = country is { Length: 2 } c && c != "ZZ" && c != "00"
            ? c
            : System.Globalization.RegionInfo.CurrentRegion.TwoLetterISORegionName;
        return Unii3Regions.Contains(cc) ? 149 : 44;
    }

    internal static int ChannelFor(AdapterProfile profile, int channel, string? country = null) =>
        IsMt7925(profile) && channel is not (44 or 149) ? Default5GhzSocialChannel(country) : channel;

    public IReadOnlyList<string> BuildArgs(RadioStart s)
    {
        bool mt7925 = IsMt7925(s.Profile);
        int channel = ChannelFor(s.Profile, s.Channel, s.Country);
        var args = new List<string> { channel.ToString(), "--width", mt7925 ? "80" : s.Width.ToString() };
        if (mt7925) args.Add("--mt7925");
        if (s.Country is { Length: 2 } c && c != "ZZ" && c != "00") args.AddRange(["--country", c]);
        if (s.StaConf is not null) args.AddRange(["--sta-config", s.StaConf]);
        if (mt7925 && s.HighThroughput) args.Add("--he80");
        return args;
    }
}

/// <summary>
/// MediaTek MT7922 / MT7921: nekodrop-radio-mtk.exe (mtkradio/).
/// Takes --country when known and, in Concurrent mode, --sta-config: its
/// host-side station joins 5 GHz networks and time-shares the card's single
/// channel with AWDL. None of the Intel-only options.
/// </summary>
public sealed class MtkRadioBackend : IRadioBackend
{
    public RadioBackendKind Kind => RadioBackendKind.MtkRadio;
    public string ExeName => "nekodrop-radio-mtk.exe";

    public RadioOptions Supported(AdapterProfile profile) =>
        RadioOptions.HighThroughput | (profile.Capabilities.SupportsConcurrentWifi ? RadioOptions.DataPlaneAccel : RadioOptions.None);

    public IReadOnlyList<string> BuildArgs(RadioStart s)
    {
        var args = new List<string> { s.Channel.ToString(), "--width", s.Width.ToString() };
        if (s.Country is { Length: 2 } c && c != "ZZ" && c != "00") args.AddRange(["--country", c]);
        if (s.StaConf is not null) args.AddRange(["--sta-config", s.StaConf]);
        if (s.HighThroughput) args.Add("--he80");
        return args;
    }
}
