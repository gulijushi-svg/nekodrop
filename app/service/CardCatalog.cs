// SPDX-License-Identifier: GPL-2.0-only
namespace NekoDrop.Service;

/// <summary>Which user-mode radio drives a card family.</summary>
public enum RadioBackendKind
{
    /// <summary>nekodrop-radio: the Intel 22000 / AX210 driver ported from ForbiddenItlwm (iwxradio).</summary>
    Iwx,
    /// <summary>winawdl's devourer (Realtek RTL8852CE): monitor and inject only, no station.
    /// The RTL8852BE runs the same daemon built from rtladio/, which adds a 5 GHz station
    /// beside AWDL (Concurrent) and keeps monitor/inject only without --sta-config.</summary>
    Devourer,
    /// <summary>nekodrop-radio-rtw89: the Realtek RTL8922AE user-mode driver (rtw89radio/): AWDL monitor/inject on demand.</summary>
    Rtw89,
    /// <summary>nekodrop-radio-mt: the MediaTek MT7902 driver ported from Linux mt76 (mtradio/): sniffer, inject,
    /// AWDL peer stations, and a 5 GHz Wi-Fi station on the host (the card moves between the router and AWDL).</summary>
    Mt76,
    /// <summary>nekodrop-radio-mtk: the MediaTek MT7922 / MT7921 user-mode driver (mtkradio/):
    /// AWDL monitor/inject and a 5 GHz Wi-Fi station on the host (experimental Concurrent mode,
    /// time-sharing the card's single channel with AWDL).</summary>
    MtkRadio,
}

/// <summary>
/// What a card family can do in nekodrop. The service asks these instead of
/// assuming Intel, so a card that cannot keep Wi-Fi beside AirDrop (no station
/// in its radio) runs on demand, and radio options it lacks are never passed.
/// </summary>
/// <param name="SupportsConcurrentWifi">the radio runs a Wi-Fi station beside AWDL (mode Concurrent)</param>
/// <param name="SupportsFastSend">the radio takes --tx-window (experimental faster sending)</param>
/// <param name="SupportsAggregate">the radio takes --aggregate (A-MPDU sending, always on since 0.1.35)</param>
/// <param name="SupportsKernelDriver">nekodrop-wlan.sys can own the card (Windows' Wi-Fi and AWDL on one driver)</param>
/// <param name="MinBarBytes">the smallest register BAR the register proxy must map (driver/regproxy MIN_BAR_LEN)</param>
/// <param name="StationOn24GHz">the radio's station joins 2.4 GHz networks too; without it a dual-band
/// network is joined at its 5 GHz access point</param>
public sealed record AdapterCapabilities(bool SupportsConcurrentWifi, bool SupportsFastSend, bool SupportsAggregate,
                                         bool SupportsKernelDriver, uint MinBarBytes, bool StationOn24GHz = true)
{
    /// <summary>
    /// The Intel cards nekodrop runs today. Also what the service assumes before
    /// it has seen a card, so a missing or unreadable card behaves as before.
    /// </summary>
    public static readonly AdapterCapabilities IntelDefault = new(true, true, true, true, 0x2000);
}

/// <summary>
/// One PCI device nekodrop knows: who makes it, which radio drives it, what it
/// can do, which register-proxy INF takes it, and how the vendor's own driver
/// is told apart from the proxy when the card is given back.
/// </summary>
/// <param name="VendorId">PCI vendor ID, four upper-case hex digits ("8086")</param>
/// <param name="DeviceId">PCI device ID, four upper-case hex digits ("43F0")</param>
/// <param name="VendorName">for logs and messages ("Intel's INF is not known")</param>
/// <param name="FamilyName">the chip family, for logs and --status ("AX200")</param>
/// <param name="Backend">which user-mode radio drives it</param>
/// <param name="Capabilities">what the service may ask of it (mode, radio options, kernel driver, BAR)</param>
/// <param name="ProxyInfName">the register proxy's INF in the install folder's driver\ directory</param>
/// <param name="ProxyService">the service a card bound to the proxy runs under</param>
/// <param name="ProxyProvider">the Provider in the proxy's INF: how it is told apart once Windows renamed it oemNN.inf</param>
/// <param name="VendorProviderPatterns">substrings of the vendor driver's ProviderName (OEM repackages included)</param>
/// <param name="Active">false: listed for diagnostics and the self-test only, never taken</param>
public sealed record AdapterProfile(string VendorId, string DeviceId, string VendorName, string FamilyName,
                                    RadioBackendKind Backend, AdapterCapabilities Capabilities,
                                    string ProxyInfName, string ProxyService, string ProxyProvider,
                                    string[] VendorProviderPatterns, bool Active, string? RadioFamily = null)
{
    /// <summary>The hardware ID Windows binds a driver to (UpdateDriverForPlugAndPlayDevices).</summary>
    public string HardwareId => $"PCI\\VEN_{VendorId}&DEV_{DeviceId}";

    /// <summary>The proxy INF's name without extension, as found inside a renamed oemNN.inf (issue #12).</summary>
    public string ProxyInfStem => Path.GetFileNameWithoutExtension(ProxyInfName);
}

/// <summary>
/// The service's single list of Wi-Fi cards and what each can do. Pure data and
/// logic (no SetupAPI, registry or files), so `NekoDropService --selftest` checks
/// it on a build machine without a card or administrator rights.
///
/// Keep the active Intel IDs in step with `kDeviceIds` in iwxradio/src/cards.h,
/// the register proxy's INF, `$SupportedIntelIds` in installer/report.ps1 and the
/// check in installer/install.ps1 (docs/HARDWARE.md).
/// </summary>
public static class CardCatalog
{
    // nekodrop's one register proxy (driver/regproxy): selects the largest
    // memory BAR (>= 8 KiB) so it covers both Intel (8 KiB BAR0) and
    // Realtek RTL8852CE (1 MiB BAR2).
    const string ProxyInf = "winawdl_regproxy.inf";
    const string ProxyService = "WUDFRd";
    const string ProxyProvider = "winairdrop project";
    // Killer (Rivet Networks) cards are Intel chips with Intel's driver repackaged.
    static readonly string[] IntelProviders = ["Intel", "Killer", "Rivet Networks"];
    // Intel BE200 (Bz/Gl, Wi-Fi 7): experimental MLD station (Concurrent &
    // on-demand, 2.4/5 GHz), no A-MPDU, no fast-send window, no kernel driver.
    /* No Concurrent Wi-Fi for now: setting up the MLD station made the BE200 firmware
     * assert on every start (#153, LINK_CONFIG timed out, then SYSASSERT). It runs on
     * demand until that is fixed on hardware. */
    static readonly AdapterCapabilities Be200Caps = new(false, false, false, false, 0x2000);
    // BE201 (FM radio, integrated CNVi): iwxradio creates the AWDL listener only after the
    // station associates, which is what lets the firmware run both (docs/BE200.md).
    static readonly AdapterCapabilities Be201Caps = new(true, false, false, false, 0x2000);

    /* The card completes no frame that waits for an acknowledgement on 2.4 GHz
     * (mtradio's --test-kinds), and a station's every frame does: 5 GHz only. */
    static readonly AdapterCapabilities MediaTekCaps = new(true, false, false, false, 0x10000, StationOn24GHz: false);
    static readonly AdapterCapabilities Mt7925Caps = new(true, false, false, false, 0x200000, StationOn24GHz: false);
    static readonly AdapterCapabilities Rtw89Caps = new(false, false, false, false, 0x100000);
    static readonly string[] MediaTekProviders = ["MediaTek"];
    /* Same Connac2 / mt7921 family as MT7902: 2.4 GHz ACKed TX is unverified on
     * MT7922, so Concurrent Wi-Fi stays 5 GHz only. MT7921 (7961 / RZ608) runs
     * On-Demand only until verified safe across Windows reboots (#72): Windows
     * keeps the vendor driver at boot and when idle, and Dispose() always hands
     * the card back on shutdown. */
    static readonly AdapterCapabilities MtkRadioCaps = new(true, false, false, false, 0x100000, StationOn24GHz: false);
    static readonly AdapterCapabilities MtkRadioOnDemandCaps = new(false, false, false, false, 0x100000, StationOn24GHz: false);
    static readonly string[] MtkRadioProviders = ["MediaTek", "AMD"];
    /* RTL8852BE (rtlradio/, nekodrop-radio-rtl.exe): the radio runs a Wi-Fi station beside
     * AWDL, time-sharing the card's one channel, so Concurrent is unlocked. This first
     * version joins 5 GHz networks only (docs/RTL8852BE-CONCURRENT-DESIGN.md): with
     * StationOn24GHz off the service looks for the network's 5 GHz access point and hands
     * the card back to Windows (AirDrop on demand) when it has none, so a 2.4 GHz link is
     * never dropped without a word. No fast send, no A-MPDU, no kernel driver, and no
     * data-plane acceleration switch: fw_ba_cam() is 8852C only, so RX Block Ack stays off
     * on the 8852B. Its registers sit in a 1 MiB BAR (>= 64 KiB), as the RTL8852CE's. */
    static readonly AdapterCapabilities Rtl8852BeCaps = new(true, false, false, false, 0x10000, StationOn24GHz: false);

    static AdapterProfile Intel(string device, string family) =>
        new("8086", device, "Intel", family, RadioBackendKind.Iwx, AdapterCapabilities.IntelDefault,
            ProxyInf, ProxyService, ProxyProvider, IntelProviders, Active: true);

    /// <summary>Every card listed, taken or not.</summary>
    public static readonly IReadOnlyList<AdapterProfile> AllProfiles =
    [
        // Qu/QuZ CNVi: AX201, 9560 class.
        Intel("43F0", "AX201 / 9560 (Qu/QuZ)"), Intel("A0F0", "AX201 / 9560 (Qu/QuZ)"),
        Intel("02F0", "AX201 / 9560 (Qu/QuZ)"), Intel("06F0", "AX201 / 9560 (Qu/QuZ)"),
        Intel("34F0", "AX201 / 9560 (Qu/QuZ)"), Intel("3DF0", "AX201 / 9560 (Qu/QuZ)"),
        Intel("4DF0", "AX201 / 9560 (Qu/QuZ)"),
        Intel("2723", "AX200"),
        // The AX210 family (Ty/So): AX210, AX211, AX411.
        Intel("2725", "AX210 / AX211 / AX411"), Intel("7A70", "AX210 / AX211 / AX411"),
        Intel("7AF0", "AX210 / AX211 / AX411"), Intel("51F0", "AX210 / AX211 / AX411"),
        Intel("51F1", "AX210 / AX211 / AX411"), Intel("54F0", "AX210 / AX211 / AX411"),
        Intel("7F70", "AX210 / AX211 / AX411"),
        // Intel AX203 on Arrow Lake (Bz family, HR radio): experimental, run on
        // real hardware by the project.
        Intel("7740", "AX203 (Bz)"),
        // Intel BE201 (Bz CNVi, FM radio): iwxradio identifies it by PCI ID.
        new AdapterProfile("8086", "A840", "Intel", "BE201 (experimental)", RadioBackendKind.Iwx, Be201Caps,
            ProxyInf, ProxyService, ProxyProvider, IntelProviders, Active: true),
        // Intel AX211 on Meteor Lake (Ma MAC, MLD firmware API): experimental.
        Intel("7E40", "AX211 (Ma, experimental)"),
        // Intel BE200 (Bz/Gl, Wi-Fi 7): experimental, untested on hardware; taken like
        // the other cards (the maintainer's call: restore gives the card back in one
        // step). Concurrent & on-demand, and --family be200 picks the Bz/MLD path in iwxradio.
        new AdapterProfile("8086", "272B", "Intel", "BE200 (experimental)", RadioBackendKind.Iwx, Be200Caps,
            ProxyInf, ProxyService, ProxyProvider, IntelProviders, Active: true, RadioFamily: "be200"),
        // Built-in on-demand backend (winawdl's devourer, nekodrop-radio-rtl.exe):
        // monitor and inject only (no station, so Concurrent runs OnDemand), and
        // its registers sit in a 1 MiB BAR (>= 64 KiB).
        new AdapterProfile("10EC", "C852", "Realtek", "RTL8852CE", RadioBackendKind.Devourer,
            new AdapterCapabilities(false, false, false, false, 0x10000),
            ProxyInf, ProxyService, ProxyProvider, ["Realtek"], Active: true),
        new AdapterProfile("10EC", "B852", "Realtek", "RTL8852BE", RadioBackendKind.Devourer, Rtl8852BeCaps,
            ProxyInf, ProxyService, ProxyProvider, ["Realtek"], Active: true),
        new AdapterProfile("10EC", "B85B", "Realtek", "RTL8852BE", RadioBackendKind.Devourer, Rtl8852BeCaps,
            ProxyInf, ProxyService, ProxyProvider, ["Realtek"], Active: true),
        // Built-in Realtek RTL8922AE (rtw89radio/, nekodrop-radio-rtw89.exe):
        // AWDL monitor and inject only (on-demand), 1 MiB BAR0.
        new AdapterProfile("10EC", "8922", "Realtek", "RTL8922AE", RadioBackendKind.Rtw89, Rtw89Caps,
            ProxyInf, ProxyService, ProxyProvider, ["Realtek"], Active: true),
        // MediaTek MT7902 (nekodrop-radio-mt.exe, ported from Linux mt76/mt7921):
        // Concurrent with a 5 GHz network (the radio's host-side station shares the
        // card's one channel with AWDL); 1 MiB BAR0.
        new AdapterProfile("14C3", "7902", "MediaTek", "MT7902", RadioBackendKind.Mt76, MediaTekCaps,
            ProxyInf, ProxyService, ProxyProvider, MediaTekProviders, Active: true),
        new AdapterProfile("14C3", "7925", "MediaTek", "MT7925", RadioBackendKind.Mt76, Mt7925Caps,
            ProxyInf, ProxyService, ProxyProvider, MediaTekProviders, Active: true),
        // AMD RZ717 is the MT7925 under AMD's ID (#195): same chip, firmware and radio.
        new AdapterProfile("14C3", "0717", "MediaTek", "MT7925 (RZ717)", RadioBackendKind.Mt76, Mt7925Caps,
            ProxyInf, ProxyService, ProxyProvider, MtkRadioProviders, Active: true),
        // MediaTek MT7922 / MT7921 (nekodrop-radio-mtk.exe, mtkradio/):
        // Concurrent with a 5 GHz network (experimental, host-side station shares
        // the card's one channel with AWDL) & On-Demand; 1 MiB BAR0.
        new AdapterProfile("14C3", "0616", "MediaTek", "MT7922 (RZ616)", RadioBackendKind.MtkRadio, MtkRadioCaps,
            ProxyInf, ProxyService, ProxyProvider, MtkRadioProviders, Active: true),
        new AdapterProfile("14C3", "7922", "MediaTek", "MT7922", RadioBackendKind.MtkRadio, MtkRadioCaps,
            ProxyInf, ProxyService, ProxyProvider, MtkRadioProviders, Active: true),
        new AdapterProfile("14C3", "7961", "MediaTek", "MT7921", RadioBackendKind.MtkRadio, MtkRadioOnDemandCaps,
            ProxyInf, ProxyService, ProxyProvider, MtkRadioProviders, Active: true),
        new AdapterProfile("14C3", "0608", "MediaTek", "MT7921 (RZ608)", RadioBackendKind.MtkRadio, MtkRadioOnDemandCaps,
            ProxyInf, ProxyService, ProxyProvider, MtkRadioProviders, Active: true),
    ];

    /// <summary>The cards the service takes.</summary>
    public static readonly IReadOnlyList<AdapterProfile> ActiveProfiles = AllProfiles.Where(p => p.Active).ToArray();

    /// <summary>
    /// Reads the vendor and device IDs from a PnP instance or hardware ID
    /// ("PCI\VEN_8086&amp;DEV_43F0&amp;SUBSYS_00748086&amp;REV_00\3&amp;11583659&amp;0&amp;A3"),
    /// in any case. The device ID must end at '&amp;', '\' or the end, so
    /// "DEV_43F01" is not "DEV_43F0".
    /// </summary>
    public static bool TryParsePciId(string instanceId, out string vendorId, out string deviceId)
    {
        vendorId = deviceId = "";
        const string pci = "PCI\\VEN_", dev = "&DEV_";
        var s = instanceId ?? "";
        if (s.Length < pci.Length + 4 + dev.Length + 4 || !s.StartsWith(pci, StringComparison.OrdinalIgnoreCase)) return false;
        var v = s.Substring(pci.Length, 4);
        if (!IsHex4(v) || string.Compare(s, pci.Length + 4, dev, 0, dev.Length, StringComparison.OrdinalIgnoreCase) != 0) return false;
        var at = pci.Length + 4 + dev.Length;
        var d = s.Substring(at, 4);
        if (!IsHex4(d)) return false;
        if (s.Length > at + 4 && s[at + 4] is not ('&' or '\\')) return false;
        vendorId = v.ToUpperInvariant();
        deviceId = d.ToUpperInvariant();
        return true;
    }

    static bool IsHex4(string s) => s.Length == 4 && s.All(Uri.IsHexDigit);

    const string Ax201SofHrId = @"PCI\VEN_8086&DEV_7AF0&SUBSYS_00748086";
    static readonly AdapterProfile Ax201SofHr = Intel("7AF0", "AX201 (SoF/HR2)") with
    {
        Capabilities = AdapterCapabilities.IntelDefault with { SupportsKernelDriver = false }
    };

    /// <summary>The profile of a card the service takes, or null (unknown, Ethernet, or listed but not active).</summary>
    public static AdapterProfile? MatchActive(string instanceId) => Classify(instanceId) is { Active: true } p ? p : null;

    /// <summary>Any listed profile, active or not (diagnostics and the self-test).</summary>
    public static AdapterProfile? Classify(string instanceId)
    {
        if (!TryParsePciId(instanceId, out var vendor, out var device)) return null;
        if (instanceId.StartsWith(Ax201SofHrId, StringComparison.OrdinalIgnoreCase) &&
            (instanceId.Length == Ax201SofHrId.Length || instanceId[Ax201SofHrId.Length] is '&' or '\\'))
            return Ax201SofHr;
        return AllProfiles.FirstOrDefault(profile => profile.VendorId == vendor && profile.DeviceId == device);
    }

    /// <summary>
    /// The mode the card can run: one whose radio has no station cannot keep
    /// Wi-Fi beside AirDrop, so Concurrent becomes OnDemand (Windows keeps
    /// Wi-Fi, the card is taken only for AirDrop). Every Intel card supports
    /// Concurrent, so for them this is the requested mode unchanged.
    /// </summary>
    public static NetMode EffectiveMode(NetMode requested, AdapterCapabilities caps) =>
        requested == NetMode.Concurrent && !caps.SupportsConcurrentWifi ? NetMode.OnDemand : requested;

    /// <summary>
    /// Whether a card may keep Windows' Wi-Fi beside AirDrop on `wifiChannel`: a card whose
    /// station joins 5 GHz only (RTL8852BE, MT7902, MT7922/MT7925) cannot share a 2.4 GHz
    /// channel with AWDL, and a radio without a station cannot keep Wi-Fi at all.
    /// </summary>
    public static bool ConcurrentOnChannel(AdapterCapabilities caps, int wifiChannel) =>
        caps.SupportsConcurrentWifi && (caps.StationOn24GHz || wifiChannel > 14);

    /// <summary>
    /// The mode for a card whose Windows Wi-Fi is on `wifiChannel`: as EffectiveMode, and
    /// Concurrent on a 2.4 GHz network becomes OnDemand for a card that joins 5 GHz only,
    /// so Windows keeps the link and AirDrop runs on demand instead of the Wi-Fi dropping
    /// without a word. The supervisor's own 5 GHz gate (scan for the network's 5 GHz access
    /// point, then give the card back when it has none) already does this for a card with
    /// StationOn24GHz off; this is the same rule in one testable place.
    /// </summary>
    public static NetMode EffectiveMode(NetMode requested, AdapterCapabilities caps, int wifiChannel) =>
        requested == NetMode.Concurrent && !ConcurrentOnChannel(caps, wifiChannel)
            ? NetMode.OnDemand
            : EffectiveMode(requested, caps);

    /// <summary>Executable name under radio\ and arguments for launching a card's radio daemon.</summary>
    public sealed record RadioLaunch(string ExeName, IReadOnlyList<string> Args, bool? AwdlHe80Override);

    /// <summary>The radio daemon and its arguments for a card: its backend's (RadioBackends.cs).</summary>
    public static RadioLaunch BuildRadioLaunch(
        AdapterProfile profile, int channel, bool kernel,
        string country, string? staConf, bool aggregate, bool fastUnlock, bool coexPlan = false,
        bool btCoexBalanced = false, bool highThroughput = false, bool ax201SofChannel149Test20MHz = false)
    {
        var backend = RadioBackends.Get(profile.Backend);
        var start = new RadioStart(profile, channel, kernel, country, staConf, aggregate, fastUnlock, coexPlan,
                                   btCoexBalanced, highThroughput);
        bool narrow = ax201SofChannel149Test20MHz && profile == Ax201SofHr && !kernel && channel == 149;
        if (narrow)
            start = start with { Width = 20, HighThroughput = false };
        var args = backend.BuildArgs(start);
        // awdld advertises HE80 only where the radio takes --he80 too.
        bool? awdlHe80 = narrow || !backend.Supported(profile).HasFlag(RadioOptions.HighThroughput) ? false
            : Mt76RadioBackend.IsMt7925(profile) ? args.Contains("--he80") : null;
        return new RadioLaunch(backend.ExeName, args, awdlHe80);
    }

    /// <summary>One model the user can pick when a card is not recognized by its ID.</summary>
    /// <param name="Key">stored in service.json and passed to the radio as --family (Intel)</param>
    public sealed record ManualModel(string Key, string Name, string VendorId, RadioBackendKind Backend,
                                     AdapterCapabilities Capabilities, string[] VendorProviderPatterns);

    static readonly AdapterCapabilities RealtekCaps = new(false, false, false, false, 0x10000);

    /// <summary>
    /// The models a card can be run as by hand (Settings, "Wi-Fi card"): each
    /// backend's families. The Intel keys are the radio's --family names
    /// (iwxradio/src/cards.h family_device).
    /// </summary>
    public static readonly IReadOnlyList<ManualModel> ManualModels =
    [
        new("qu", "Intel AX201 / 9560 (Qu, CNVi)", "8086", RadioBackendKind.Iwx, AdapterCapabilities.IntelDefault, IntelProviders),
        new("ax200", "Intel AX200", "8086", RadioBackendKind.Iwx, AdapterCapabilities.IntelDefault, IntelProviders),
        new("ax210", "Intel AX210 (discrete)", "8086", RadioBackendKind.Iwx, AdapterCapabilities.IntelDefault, IntelProviders),
        new("so", "Intel AX211 / AX411 (So, CNVi)", "8086", RadioBackendKind.Iwx, AdapterCapabilities.IntelDefault, IntelProviders),
        new("be200", "Intel BE200 (experimental)", "8086", RadioBackendKind.Iwx, Be200Caps, IntelProviders),
        new("rtl8852ce", "Realtek RTL8852CE", "10EC", RadioBackendKind.Devourer, RealtekCaps, ["Realtek"]),
        new("rtl8852be", "Realtek RTL8852BE", "10EC", RadioBackendKind.Devourer, Rtl8852BeCaps, ["Realtek"]),
        new("rtl8922ae", "Realtek RTL8922AE", "10EC", RadioBackendKind.Rtw89, Rtw89Caps, ["Realtek"]),
        new("mt7902", "MediaTek MT7902", "14C3", RadioBackendKind.Mt76, MediaTekCaps, MediaTekProviders),
        new("mt7925", "MediaTek MT7925", "14C3", RadioBackendKind.Mt76, Mt7925Caps, MediaTekProviders),
        new("mt7922", "MediaTek MT7922 / MT7921 (RZ616 / RZ608)", "14C3", RadioBackendKind.MtkRadio, MtkRadioCaps, MtkRadioProviders),
    ];

    /// <summary>
    /// A profile for a card the user matched to a model by hand, or null when
    /// the model is unknown or the card's vendor is not the model's.
    /// </summary>
    public static AdapterProfile? ManualProfile(string instanceOrHardwareId, string modelKey)
    {
        if (!TryParsePciId(instanceOrHardwareId, out var v, out var d)) return null;
        var m = ManualModels.FirstOrDefault(x => x.Key == modelKey);
        if (m is null || m.VendorId != v || (m.Key == "mt7925" && d is not ("7925" or "0717"))) return null;
        if (m.Backend == RadioBackendKind.Rtw89 && d != "8922") return null;
        return new AdapterProfile(v, d, v switch { "8086" => "Intel", "14C3" => "MediaTek", _ => "Realtek" }, m.Name + " (chosen in settings)", m.Backend,
                                  m.Capabilities, ProxyInf, ProxyService, ProxyProvider, m.VendorProviderPatterns,
                                  Active: true, RadioFamily: m.Backend == RadioBackendKind.Iwx ? m.Key : null);
    }

    /// <summary>
    /// Whether a bound driver's provider is the card vendor's own driver: never
    /// the register proxy, otherwise any of the vendor's provider names.
    /// </summary>
    public static bool IsVendorProviderMatch(AdapterProfile profile, string provider)
    {
        if (string.IsNullOrWhiteSpace(provider)) return false;
        if (string.Equals(provider.Trim(), profile.ProxyProvider, StringComparison.OrdinalIgnoreCase)) return false;
        return profile.VendorProviderPatterns.Any(p => provider.Contains(p, StringComparison.OrdinalIgnoreCase));
    }

    /// <summary>Offline checks of the list and the functions above; returns the failures (empty: all passed).</summary>
    public static IReadOnlyList<string> SelfTest()
    {
        var fail = new List<string>();
        void Check(bool ok, string what) { if (!ok) fail.Add(what); }

        // The Intel IDs checked below, plus the Ma AX211 (7E40), BE200, RTL8852CE, RTL8852BE (B852/B85B),
        // RTL8922AE, MT7902, MT7925 and its RZ717 ID (#195), and four MT7922/MT7921 IDs: 30 active profiles.
        string[] intel = ["43F0", "A0F0", "02F0", "06F0", "34F0", "3DF0", "4DF0",
                          "2723", "2725", "7A70", "7AF0", "51F0", "51F1", "54F0", "7F70", "7740", "A840", "7E40"];
        Check(ActiveProfiles.Count == intel.Length + 12, $"{ActiveProfiles.Count} active profiles, expected {intel.Length + 12}");
        Check(AllProfiles.Count == ActiveProfiles.Count, $"{AllProfiles.Count} total profiles, expected {ActiveProfiles.Count}");
        foreach (var dev in intel)
        {
            var id = $"PCI\\VEN_8086&DEV_{dev}&SUBSYS_00908086&REV_00\\3&11583659&0&A3";
            var p = MatchActive(id);
            if (p is null) { fail.Add($"8086:{dev} is not taken"); continue; }
            Check(p.HardwareId == $"PCI\\VEN_8086&DEV_{dev}", $"8086:{dev} hardware ID {p.HardwareId}");
            Check(p.VendorName == "Intel" && p.Backend == RadioBackendKind.Iwx, $"8086:{dev} vendor {p.VendorName} backend {p.Backend}");
            var expectedCaps = dev == "A840" ? Be201Caps : AdapterCapabilities.IntelDefault;
            Check(p.Capabilities == expectedCaps, $"8086:{dev} capabilities {p.Capabilities}");
            Check(p.Capabilities.MinBarBytes == 0x2000, $"8086:{dev} BAR {p.Capabilities.MinBarBytes:x}");
            Check(p.ProxyInfName == "winawdl_regproxy.inf" && p.ProxyInfStem == "winawdl_regproxy",
                  $"8086:{dev} proxy INF {p.ProxyInfName}");
            Check(p.ProxyService == "WUDFRd" && p.ProxyProvider == "winairdrop project", $"8086:{dev} proxy service/provider");
            foreach (var m in Enum.GetValues<NetMode>())
            {
                var expected = m == NetMode.Concurrent && !expectedCaps.SupportsConcurrentWifi ? NetMode.OnDemand : m;
                var actual = EffectiveMode(m, p.Capabilities);
                Check(actual == expected, $"8086:{dev} mode {m} became {actual}, expected {expected}");
            }
        }

        // Parsing: case, boundaries, other buses.
        Check(TryParsePciId("pci\\ven_8086&dev_43f0&subsys_00748086\\3&1", out var v1, out var d1) && v1 == "8086" && d1 == "43F0",
              "lower-case instance ID not parsed");
        Check(MatchActive("pci\\ven_8086&dev_43f0&subsys_00748086\\3&1") is not null, "lower-case instance ID not taken");
        Check(TryParsePciId("PCI\\VEN_8086&DEV_43F0", out _, out _), "bare hardware ID not parsed");
        Check(TryParsePciId("PCI\\VEN_8086&DEV_43F0\\3&1", out _, out _), "ID ending in '\\' not parsed");
        Check(!TryParsePciId("PCI\\VEN_8086&DEV_43F01&SUBSYS_0", out _, out _), "five-digit device ID parsed");
        Check(!TryParsePciId("PCI\\VEN_8086&DEV_43F", out _, out _), "three-digit device ID parsed");
        Check(!TryParsePciId("PCI\\VEN_80G6&DEV_43F0", out _, out _), "non-hex vendor ID parsed");
        Check(!TryParsePciId("PCI\\VEN_8086&SUBSYS_00748086", out _, out _), "ID without DEV_ parsed");
        Check(!TryParsePciId("USB\\VID_0BDA&PID_8812\\1", out _, out _), "USB ID parsed");
        Check(!TryParsePciId("", out _, out _), "empty ID parsed");

        const string sofHrId = @"PCI\VEN_8086&DEV_7AF0&SUBSYS_00748086";
        var sofHr = MatchActive(sofHrId + @"&REV_11\3&1");
        Check(sofHr?.FamilyName == "AX201 (SoF/HR2)" &&
              MatchActive(sofHrId.ToLowerInvariant()) == sofHr && MatchActive(sofHrId + @"\3&1") == sofHr,
              "7AF0:00748086 SoF/HR2 variant not identified");
        foreach (var other in new[] { @"PCI\VEN_8086&DEV_7AF0", sofHrId + "0", sofHrId.Replace("00748086", "00908086"),
                                      sofHrId.Replace("00748086", "00741028"), @"PCI\VEN_8086&DEV_7AF0\SUBSYS_00748086",
                                      sofHrId.Replace("7AF0", "43F0") })
            Check(MatchActive(other) != sofHr, $"identified {other} as the SoF/HR2 variant");

        // Built-in Realtek RTL8852CE: active, Devourer backend, forced to on demand.
        const string rtl = "PCI\\VEN_10EC&DEV_C852&SUBSYS_C85210EC\\4&1";
        var r = MatchActive(rtl);
        if (r is null) fail.Add("10EC:C852 is not active");
        else
        {
            Check(Classify(rtl) == r, "10EC:C852 Classify and MatchActive disagree");
            Check(MatchActive("pci\\ven_10ec&dev_c852&subsys_c85210ec\\4&1") == r, "lower-case 10EC:C852 not taken");
            Check(r.HardwareId == "PCI\\VEN_10EC&DEV_C852", $"10EC:C852 hardware ID {r.HardwareId}");
            Check(r.VendorName == "Realtek" && r.Backend == RadioBackendKind.Devourer, $"10EC:C852 vendor {r.VendorName} backend {r.Backend}");
            Check(!r.Capabilities.SupportsConcurrentWifi && !r.Capabilities.SupportsFastSend &&
                  !r.Capabilities.SupportsAggregate && !r.Capabilities.SupportsKernelDriver, "10EC:C852 capabilities");
            Check(r.Capabilities.MinBarBytes == 0x10000, $"10EC:C852 BAR {r.Capabilities.MinBarBytes:x}");
            Check(EffectiveMode(NetMode.Concurrent, r.Capabilities) == NetMode.OnDemand, "10EC:C852 Concurrent not forced to OnDemand");
            Check(EffectiveMode(NetMode.OnDemand, r.Capabilities) == NetMode.OnDemand, "10EC:C852 OnDemand changed");
            Check(EffectiveMode(NetMode.Off, r.Capabilities) == NetMode.Off, "10EC:C852 Off changed");
            Check(IsVendorProviderMatch(r, "Realtek Semiconductor Corp."), "Realtek provider not matched");
            Check(!IsVendorProviderMatch(r, "Intel"), "Intel provider matched as Realtek's");
            Check(!IsVendorProviderMatch(r, "winairdrop project"), "proxy provider matched as Realtek's");
        }
        foreach (var dev in new[] { "B852", "B85B" })
        {
            var id = $"PCI\\VEN_10EC&DEV_{dev}&SUBSYS_54711A3B&REV_00\\4&1";
            var beRtl = MatchActive(id);
            if (beRtl is null) { fail.Add($"10EC:{dev} is not active"); continue; }
            Check(Classify(id) == beRtl, $"10EC:{dev} Classify and MatchActive disagree");
            Check(beRtl.VendorName == "Realtek" && beRtl.FamilyName == "RTL8852BE" && beRtl.Backend == RadioBackendKind.Devourer,
                  $"10EC:{dev} vendor/family/backend");
            /* Concurrent is unlocked (rtlradio/), on 5 GHz only: the RTL8852CE stays on demand. */
            Check(beRtl.Capabilities.SupportsConcurrentWifi && !beRtl.Capabilities.SupportsFastSend &&
                  !beRtl.Capabilities.SupportsAggregate && !beRtl.Capabilities.SupportsKernelDriver &&
                  !beRtl.Capabilities.StationOn24GHz && beRtl.Capabilities.MinBarBytes == 0x10000,
                  $"10EC:{dev} capabilities");
            Check(EffectiveMode(NetMode.Concurrent, beRtl.Capabilities) == NetMode.Concurrent, $"10EC:{dev} Concurrent not kept");
            Check(EffectiveMode(NetMode.OnDemand, beRtl.Capabilities) == NetMode.OnDemand, $"10EC:{dev} OnDemand changed");
            Check(EffectiveMode(NetMode.Concurrent, beRtl.Capabilities, 149) == NetMode.Concurrent, $"10EC:{dev} Concurrent on 5 GHz");
            Check(EffectiveMode(NetMode.Concurrent, beRtl.Capabilities, 6) == NetMode.OnDemand, $"10EC:{dev} Concurrent on 2.4 GHz not on demand");
            Check(ConcurrentOnChannel(beRtl.Capabilities, 44) && ConcurrentOnChannel(beRtl.Capabilities, 149) &&
                  !ConcurrentOnChannel(beRtl.Capabilities, 1) && !ConcurrentOnChannel(beRtl.Capabilities, 14),
                  $"10EC:{dev} 5 GHz-only Concurrent gate");
            Check(RadioBackends.Get(beRtl.Backend).Supported(beRtl) == RadioOptions.HighThroughput,
                  $"10EC:{dev} options (no data-plane acceleration: 8852B has no RX BA CAM)");
        }
        var beManual = ManualProfile(@"PCI\VEN_10EC&DEV_B852", "rtl8852be");
        Check(beManual is not null && beManual.Backend == RadioBackendKind.Devourer && beManual.RadioFamily == null &&
              beManual.Capabilities == Rtl8852BeCaps, "manual rtl8852be profile");

        // Radio launch planning for Intel (Iwx) and Realtek (Devourer).
        static bool SameLaunch(RadioLaunch got, string exe, params string[] args) =>
            got.ExeName == exe && got.Args.SequenceEqual(args);

        if (sofHr is not null)
        {
            Check(sofHr.Backend == RadioBackendKind.Iwx && sofHr.Capabilities is
                  { SupportsKernelDriver: false, SupportsConcurrentWifi: true, SupportsFastSend: true, SupportsAggregate: true,
                    MinBarBytes: 0x2000, StationOn24GHz: true } &&
                  EffectiveMode(NetMode.Concurrent, sofHr.Capabilities) == NetMode.Concurrent,
                  "SoF/HR2 must use the user-mode Intel backend with station support");
            RadioLaunch Plan(AdapterProfile profile, int channel, bool kernel, bool probe, string? staConf = null) =>
                BuildRadioLaunch(profile, channel, kernel, "CN", staConf, true, false, highThroughput: true, ax201SofChannel149Test20MHz: probe);
            var narrow = Plan(sofHr, 149, false, true);
            Check(narrow.AwdlHe80Override is false &&
                  SameLaunch(narrow, "nekodrop-radio.exe", "149", "--width", "20", "--country", "CN", "--tx-window", "64", "--aggregate"),
                  "SoF/HR2 width probe must keep channel 149 and disable HE80 on both daemons");
            const string stationConfig = @"C:\run\sta.conf";
            var withStation = Plan(sofHr, 149, false, true, stationConfig);
            Check(withStation.AwdlHe80Override is false && SameLaunch(withStation, "nekodrop-radio.exe", "149", "--width", "20", "--country", "CN",
                                                      "--sta-config", stationConfig, "--tx-window", "64", "--aggregate"),
                  "SoF/HR2 width probe must preserve the station config and disable HE80 on both daemons");
            var generic = MatchActive(@"PCI\VEN_8086&DEV_7AF0")!;
            Check(MatchActive(sofHrId.Replace("00748086", "00741028")) == generic && generic.Capabilities == AdapterCapabilities.IntelDefault,
                  "7AF0 with the same subsystem device but another subsystem vendor must keep its generic capabilities");
            var defaults = new ServiceConfig();
            var defaultLaunch = BuildRadioLaunch(sofHr, 149, false, "CN", null, true, false, highThroughput: defaults.HighThroughput,
                                                 ax201SofChannel149Test20MHz: defaults.Ax201SofChannel149Test20MHz ?? true);
            Check(defaults.Ax201SofChannel149Test20MHz is null && defaultLaunch.AwdlHe80Override is false &&
                  SameLaunch(defaultLaunch, "nekodrop-radio.exe", "149", "--width", "20", "--country", "CN", "--tx-window", "64", "--aggregate"),
                  "SoF/HR2 clean configuration must use 20 MHz on channel 149");
            var optOut = System.Text.Json.JsonSerializer.Deserialize<ServiceConfig>("{\"Ax201SofChannel149Test20MHz\":false}")!;
            Check(optOut.Ax201SofChannel149Test20MHz is false, "SoF/HR2 20 MHz opt-out not read from service.json");
            var normal = Plan(sofHr, 149, false, false);
            Check(normal.AwdlHe80Override is null && normal.Args.SequenceEqual(Plan(generic, 149, false, false).Args) &&
                  SameLaunch(normal, "nekodrop-radio.exe", "149", "--width", "80", "--country", "CN", "--tx-window", "64", "--aggregate", "--he80"),
                  "SoF/HR2 default launch changed");
            foreach (var (profile, channel, kernel) in new[] { (generic, 149, false), (sofHr, 44, false), (sofHr, 6, false), (sofHr, 149, true) })
            {
                var original = Plan(profile, channel, kernel, false);
                var enabled = Plan(profile, channel, kernel, true);
                Check(original.AwdlHe80Override is null && enabled.AwdlHe80Override is null &&
                      original.Args.SequenceEqual(enabled.Args), "SoF/HR2 probe escaped its scope");
            }
        }

        var iwx = ActiveProfiles[0];
        Check(iwx.Backend == RadioBackendKind.Iwx, $"ActiveProfiles[0] backend {iwx.Backend}, expected Iwx");
        Check(SameLaunch(BuildRadioLaunch(iwx, 6, false, "", null, false, false),
                         "nekodrop-radio.exe", "6", "--width", "20", "--tx-window", "64"),
              "Iwx ch 6 default launch args");
        Check(SameLaunch(BuildRadioLaunch(iwx, 149, false, "JP", @"C:\run\sta.conf", true, true),
                         "nekodrop-radio.exe", "149", "--width", "80", "--country", "JP",
                         "--sta-config", @"C:\run\sta.conf", "--tx-window", "64", "--aggregate", "--fast-unlock"),
              "Iwx full flags launch args");
        Check(SameLaunch(BuildRadioLaunch(iwx, 149, false, "", @"C:\run\sta.conf", false, false, true),
                         "nekodrop-radio.exe", "149", "--width", "80", "--sta-config", @"C:\run\sta.conf",
                         "--tx-window", "64", "--coex-plan"),
              "Iwx coexistence plan launch args");
        Check(SameLaunch(BuildRadioLaunch(iwx, 44, true, "US", null, true, true, true),
                         "nekodrop-radio.exe", "44", "--width", "80", "--kernel", "--country", "US"),
              "Iwx kernel mode must suppress the user-mode radio's options");
        Check(SameLaunch(BuildRadioLaunch(iwx, 149, false, "", null, false, false, btCoexBalanced: true),
                         "nekodrop-radio.exe", "149", "--width", "80", "--tx-window", "64", "--bt-coex", "1"),
              "Iwx balanced Bluetooth coexistence launch args");
        Check(SameLaunch(BuildRadioLaunch(iwx, 149, true, "", null, false, false, btCoexBalanced: true),
                         "nekodrop-radio.exe", "149", "--width", "80", "--kernel"),
              "Iwx kernel mode must suppress --bt-coex");
        Check(SameLaunch(BuildRadioLaunch(iwx, 149, false, "", null, true, false, highThroughput: true),
                         "nekodrop-radio.exe", "149", "--width", "80", "--tx-window", "64", "--aggregate", "--he80"),
              "Iwx high-throughput launch args");
        Check(SameLaunch(BuildRadioLaunch(iwx, 149, true, "", null, true, false, highThroughput: true),
                         "nekodrop-radio.exe", "149", "--width", "80", "--kernel"),
              "Iwx kernel mode must suppress --he80");
        if (r is not null)
        {
            Check(SameLaunch(BuildRadioLaunch(r, 6, true, "JP", @"C:\run\sta.conf", true, true),
                             "nekodrop-radio-rtl.exe", "6", "--width", "20"),
                  "Devourer ch 6 must strip all Intel flags");
            Check(SameLaunch(BuildRadioLaunch(r, 149, false, "", null, false, false, btCoexBalanced: true),
                             "nekodrop-radio-rtl.exe", "149", "--width", "80"),
                  "Devourer must not get --bt-coex");
            Check(SameLaunch(BuildRadioLaunch(r, 149, false, "", null, false, false),
                             "nekodrop-radio-rtl.exe", "149", "--width", "80"),
                  "Devourer ch 149 default launch args");
        }
        /* RTL8852BE (rtlradio/): Concurrent hands the radio its station config and nothing
         * else; without one (exclusive, or on demand) the command line is the RTL8852CE's. */
        var beLaunch = MatchActive("PCI\\VEN_10EC&DEV_B852&SUBSYS_54711A3B&REV_00\\4&1");
        if (beLaunch is null) fail.Add("10EC:B852 is not active");
        else
        {
            Check(SameLaunch(BuildRadioLaunch(beLaunch, 149, false, "JP", @"C:\run\sta.conf", true, true, true, true, highThroughput: true),
                             "nekodrop-radio-rtl.exe", "149", "--width", "80", "--sta-config", @"C:\run\sta.conf"),
                  "RTL8852BE Concurrent launch args");
            Check(SameLaunch(BuildRadioLaunch(beLaunch, 6, false, "", null, false, false),
                             "nekodrop-radio-rtl.exe", "6", "--width", "20"),
                  "RTL8852BE exclusive launch args");
        }

        // Built-in Realtek RTL8922AE (10EC:8922): active, Rtw89 backend, forced to on demand, 1 MiB BAR.
        const string rtw89Id = "PCI\\VEN_10EC&DEV_8922&SUBSYS_892210EC&REV_01\\4&1";
        var r89 = MatchActive(rtw89Id);
        if (r89 is null) fail.Add("10EC:8922 is not active");
        else
        {
            Check(Classify(rtw89Id) == r89, "10EC:8922 Classify and MatchActive disagree");
            Check(MatchActive("pci\\ven_10ec&dev_8922&subsys_892210ec&rev_01\\4&1") == r89, "lower-case 10EC:8922 not taken");
            Check(r89.HardwareId == "PCI\\VEN_10EC&DEV_8922", $"10EC:8922 hardware ID {r89.HardwareId}");
            Check(r89.VendorName == "Realtek" && r89.FamilyName == "RTL8922AE" && r89.Backend == RadioBackendKind.Rtw89,
                  $"10EC:8922 vendor {r89.VendorName} family {r89.FamilyName} backend {r89.Backend}");
            Check(!r89.Capabilities.SupportsConcurrentWifi && !r89.Capabilities.SupportsFastSend &&
                  !r89.Capabilities.SupportsAggregate && !r89.Capabilities.SupportsKernelDriver, "10EC:8922 capabilities");
            Check(r89.Capabilities.MinBarBytes == 0x100000, $"10EC:8922 BAR {r89.Capabilities.MinBarBytes:x}");
            Check(EffectiveMode(NetMode.Concurrent, r89.Capabilities) == NetMode.OnDemand, "10EC:8922 Concurrent not forced to OnDemand");
            Check(EffectiveMode(NetMode.OnDemand, r89.Capabilities) == NetMode.OnDemand, "10EC:8922 OnDemand changed");
            Check(EffectiveMode(NetMode.Off, r89.Capabilities) == NetMode.Off, "10EC:8922 Off changed");
            Check(IsVendorProviderMatch(r89, "Realtek Semiconductor Corp."), "10EC:8922 Realtek provider not matched");
            Check(!IsVendorProviderMatch(r89, "Intel"), "Intel provider matched as Realtek 8922's");
            Check(!IsVendorProviderMatch(r89, "winairdrop project"), "proxy provider matched as Realtek 8922's");
            Check(SameLaunch(BuildRadioLaunch(r89, 6, true, "ZZ", @"C:\run\sta.conf", true, true, true, true, highThroughput: true),
                             "nekodrop-radio-rtw89.exe", "6", "--width", "20"),
                  "Rtw89 ch 6 launch args must strip unsupported flags and ZZ country");
            Check(SameLaunch(BuildRadioLaunch(r89, 149, false, "00", null, false, false),
                             "nekodrop-radio-rtw89.exe", "149", "--width", "80"),
                  "Rtw89 ch 149 launch args must omit 00 country");
            Check(SameLaunch(BuildRadioLaunch(r89, 149, true, "CA", @"C:\run\sta.conf", true, true, true, true, highThroughput: true),
                             "nekodrop-radio-rtw89.exe", "149", "--width", "80", "--country", "CA"),
                  "Rtw89 ch 149 launch args with CA country");
        }
        var mr89 = ManualProfile("PCI\\VEN_10EC&DEV_8922", "rtl8922ae");
        Check(mr89 is { Backend: RadioBackendKind.Rtw89, RadioFamily: null }, "manual rtl8922ae profile");
        Check(ManualProfile(@"PCI\VEN_10EC&DEV_C852", "rtl8922ae") is null, "manual rtl8922ae rejects other Realtek device IDs");

        // Built-in MediaTek MT7902: active, Mt76 backend, Concurrent kept; the station
        // config and the country go to the radio, no Intel option does.
        var mt = MatchActive("PCI\\VEN_14C3&DEV_7902&SUBSYS_60401A3B&REV_00\\6&1");
        if (mt is null) fail.Add("14C3:7902 is not active");
        else
        {
            Check(mt.VendorName == "MediaTek" && mt.Backend == RadioBackendKind.Mt76, $"14C3:7902 vendor {mt.VendorName} backend {mt.Backend}");
            Check(mt.Capabilities.SupportsConcurrentWifi && !mt.Capabilities.SupportsFastSend &&
                  !mt.Capabilities.SupportsAggregate && !mt.Capabilities.SupportsKernelDriver &&
                  !mt.Capabilities.StationOn24GHz, "14C3:7902 capabilities");
            Check(AdapterCapabilities.IntelDefault.StationOn24GHz, "Intel station must keep 2.4 GHz");
            Check(EffectiveMode(NetMode.Concurrent, mt.Capabilities) == NetMode.Concurrent, "14C3:7902 Concurrent changed");
            Check(SameLaunch(BuildRadioLaunch(mt, 44, false, "JP", @"C:\run\sta.conf", true, true, true, true, highThroughput: true),
                             "nekodrop-radio-mt.exe", "44", "--width", "80", "--country", "JP", "--sta-config", @"C:\run\sta.conf"),
                  "Mt76 MT7902 launch args with a station must omit --he80");
            Check(SameLaunch(BuildRadioLaunch(mt, 6, false, "", null, false, false),
                             "nekodrop-radio-mt.exe", "6", "--width", "20"),
                  "Mt76 ch 6 default launch args");
        }
        Check(MatchActive(@"PCI\VEN_14C3&DEV_7925&SUBSYS_60001A3B") is { } mt7925 &&
              EffectiveMode(NetMode.Concurrent, mt7925.Capabilities) == NetMode.Concurrent &&
              !mt7925.Capabilities.StationOn24GHz &&
              BuildRadioLaunch(mt7925, 149, false, "TW", null, true, true, ax201SofChannel149Test20MHz: true).AwdlHe80Override is false &&
              BuildRadioLaunch(mt7925, 149, false, "TW", null, true, true, highThroughput: true,
                               ax201SofChannel149Test20MHz: true).AwdlHe80Override is true &&
              SameLaunch(BuildRadioLaunch(mt7925, 6, false, "TW", @"C:\run\sta.conf", true, true),
                         "nekodrop-radio-mt.exe", "149", "--width", "80", "--mt7925", "--country", "TW",
                         "--sta-config", @"C:\run\sta.conf") &&
              SameLaunch(BuildRadioLaunch(mt7925, 6, false, "TW", @"C:\run\sta.conf", true, true, highThroughput: true),
                         "nekodrop-radio-mt.exe", "149", "--width", "80", "--mt7925", "--country", "TW",
                         "--sta-config", @"C:\run\sta.conf", "--he80") &&
              SameLaunch(BuildRadioLaunch(mt7925, 6, false, "JP", null, true, true),
                         "nekodrop-radio-mt.exe", "44", "--width", "80", "--mt7925", "--country", "JP"),
              "MT7925 launch: 5 GHz Concurrent & OnDemand, 80 MHz (149 in TW, 44 in JP, --he80 in high-throughput)");
        // RZ717 (#195) runs exactly as the MT7925, by hand too.
        Check(MatchActive(@"PCI\VEN_14C3&DEV_0717&SUBSYS_071714C3&REV_00\4&1") is { } rz717 &&
              rz717.FamilyName == "MT7925 (RZ717)" && rz717.Capabilities == Mt7925Caps && Mt76RadioBackend.IsMt7925(rz717) &&
              IsVendorProviderMatch(rz717, "MediaTek, Inc.") &&
              SameLaunch(BuildRadioLaunch(rz717, 6, false, "JP", null, true, true),
                         "nekodrop-radio-mt.exe", "44", "--width", "80", "--mt7925", "--country", "JP") &&
              ManualProfile(@"PCI\VEN_14C3&DEV_0717", "mt7925") is not null && ManualProfile(@"PCI\VEN_14C3&DEV_7902", "mt7925") is null,
              "RZ717 (14C3:0717) not run as the MT7925");
        Check(Supervisor.NormalizeRadioLine("10:00:05.100 radio: ready on channel 149, waiting for a client") ==
                  "ready on channel 149, waiting for a client" &&
              Supervisor.NormalizeRadioLine("[+001.643s] radio: ready on channel 149, waiting for a client") ==
                  "ready on channel 149, waiting for a client" &&
              Supervisor.NormalizeRadioLine("radio: [+001.852s] event: wifi connected") ==
                  "event: wifi connected",
              "Supervisor radio line normalization");

        // Built-in MediaTek MT7922 / MT7921: active, MtkRadio backend, 1 MiB BAR.
        // MT7922 keeps Concurrent (5 GHz only); MT7921 (7961/0608) is forced to OnDemand (#72).
        foreach (var (dev, family, concurrent) in new[] { ("0616", "MT7922 (RZ616)", true), ("7922", "MT7922", true),
                                                          ("7961", "MT7921", false), ("0608", "MT7921 (RZ608)", false) })
        {
            var id = $"PCI\\VEN_14C3&DEV_{dev}&SUBSYS_E0CD1A3B&REV_00\\4&1";
            var mtk = MatchActive(id);
            if (mtk is null) { fail.Add($"14C3:{dev} is not active"); continue; }
            Check(Classify(id) == mtk, $"14C3:{dev} Classify and MatchActive disagree");
            Check(MatchActive($"pci\\ven_14c3&dev_{dev.ToLowerInvariant()}&subsys_e0cd1a3b\\4&1") == mtk,
                  $"lower-case 14C3:{dev} not taken");
            Check(mtk.HardwareId == $"PCI\\VEN_14C3&DEV_{dev}", $"14C3:{dev} hardware ID {mtk.HardwareId}");
            Check(mtk.VendorName == "MediaTek" && mtk.FamilyName == family && mtk.Backend == RadioBackendKind.MtkRadio,
                  $"14C3:{dev} vendor {mtk.VendorName} family {mtk.FamilyName} backend {mtk.Backend}");
            Check(mtk.Capabilities.SupportsConcurrentWifi == concurrent && !mtk.Capabilities.SupportsFastSend &&
                  !mtk.Capabilities.SupportsAggregate && !mtk.Capabilities.SupportsKernelDriver &&
                  !mtk.Capabilities.StationOn24GHz,
                  $"14C3:{dev} capabilities");
            Check(mtk.Capabilities.MinBarBytes == 0x100000, $"14C3:{dev} BAR {mtk.Capabilities.MinBarBytes:x}");
            Check(EffectiveMode(NetMode.Concurrent, mtk.Capabilities) == (concurrent ? NetMode.Concurrent : NetMode.OnDemand),
                  $"14C3:{dev} Concurrent mode mismatch");
            Check(EffectiveMode(NetMode.OnDemand, mtk.Capabilities) == NetMode.OnDemand, $"14C3:{dev} OnDemand changed");
            Check(EffectiveMode(NetMode.Off, mtk.Capabilities) == NetMode.Off, $"14C3:{dev} Off changed");
            Check(IsVendorProviderMatch(mtk, "MediaTek, Inc."), $"14C3:{dev} MediaTek provider not matched");
            Check(IsVendorProviderMatch(mtk, "AMD"), $"14C3:{dev} AMD provider not matched");
            Check(!IsVendorProviderMatch(mtk, "Intel"), $"14C3:{dev} Intel provider matched as MediaTek's");
            Check(!IsVendorProviderMatch(mtk, "winairdrop project"), $"14C3:{dev} proxy provider matched as MediaTek's");
            Check(SameLaunch(BuildRadioLaunch(mtk, 149, true, "JP", @"C:\run\sta.conf", true, true, true, true),
                             "nekodrop-radio-mtk.exe", "149", "--width", "80", "--country", "JP",
                             "--sta-config", @"C:\run\sta.conf"),
                  $"MtkRadio 14C3:{dev} ch 149 launch args with a station");
            Check(SameLaunch(BuildRadioLaunch(mtk, 6, false, "ZZ", null, false, false),
                             "nekodrop-radio-mtk.exe", "6", "--width", "20"),
                  $"MtkRadio 14C3:{dev} ch 6 launch args (ZZ omitted)");
            Check(SameLaunch(BuildRadioLaunch(mtk, 44, false, "00", null, false, false),
                             "nekodrop-radio-mtk.exe", "44", "--width", "80"),
                  $"MtkRadio 14C3:{dev} ch 44 launch args (00 omitted)");
            Check(SameLaunch(BuildRadioLaunch(mtk, 149, false, "JP", null, false, false, highThroughput: true),
                             "nekodrop-radio-mtk.exe", "149", "--width", "80", "--country", "JP", "--he80"),
                  $"MtkRadio 14C3:{dev} high-throughput launch args");
        }

        // Driver-store fallback when no vendor INF was recorded: the newest Net INF naming the card, never ours.
        {
            var p7922 = Classify(@"PCI\VEN_14C3&DEV_7922")!;
            var t0 = new DateTime(2026, 1, 1, 0, 0, 0, DateTimeKind.Utc);
            var mtk = "[Version]\r\nClass=Net\r\nProvider=%MTK%\r\n[MTK.NTamd64]\r\n%D%=I,PCI\\VEN_14C3&DEV_7922&SUBSYS_59111A3B\r\n";
            var other = "[Version]\nClass=Net\n[M]\n%D%=I,PCI\\VEN_14C3&DEV_7902\n";
            var five = "[Version]\nClass=Net\n[M]\n%D%=I,PCI\\VEN_14C3&DEV_79221\n";
            var bt = "[Version]\nClass=Bluetooth\n[M]\n%D%=I,PCI\\VEN_14C3&DEV_7922\n";
            var ours = "[Version]\nClass=Net\nProvider=\"winairdrop project\"\n; winawdl_regproxy\n%D%=I,PCI\\VEN_14C3&DEV_7922\n";
            Check(Card.PickVendorInf([(@"C:\Windows\INF\oem12.inf", mtk, t0), (@"C:\Windows\INF\oem13.inf", other, t0.AddDays(9)),
                                      (@"C:\Windows\INF\oem14.inf", five, t0.AddDays(9)), (@"C:\Windows\INF\oem15.inf", bt, t0.AddDays(9)),
                                      (@"C:\Windows\INF\oem88.inf", ours, t0.AddDays(9))], p7922) == @"C:\Windows\INF\oem12.inf",
                  "driver-store fallback did not pick the card's vendor INF");
            Check(Card.PickVendorInf([(@"C:\Windows\INF\oem88.inf", ours, t0), (@"C:\Windows\INF\oem13.inf", other, t0)], p7922) == "",
                  "driver-store fallback picked nekodrop's own or another chip's INF");
            Check(Card.PickVendorInf([(@"C:\Windows\INF\oem12.inf", mtk, t0), (@"C:\Windows\INF\oem16.inf", mtk, t0.AddDays(1))], p7922) ==
                  @"C:\Windows\INF\oem16.inf", "driver-store fallback did not prefer the newest INF");
        }

        // Every backend kind, profile and manual model has a registered radio backend.
        foreach (var k in Enum.GetValues<RadioBackendKind>())
            Check(RadioBackends.Registered.Any(b => b.Kind == k), $"no radio backend registered for {k}");
        foreach (var bk in AllProfiles.Select(x => x.Backend).Concat(ManualModels.Select(x => x.Backend)).Distinct())
            Check(RadioBackends.Registered.Any(b => b.Kind == bk), $"profile backend {bk} has no radio backend");

        // Manual models: by vendor, Intel ones pass --family, Realtek none.
        var mq = ManualProfile("PCI\\VEN_8086&DEV_9999&SUBSYS_00748086\\3&1", "qu");
        if (mq is null) fail.Add("manual qu on 8086:9999 refused");
        else
        {
            Check(mq.HardwareId == "PCI\\VEN_8086&DEV_9999" && mq.Backend == RadioBackendKind.Iwx && mq.RadioFamily == "qu",
                  $"manual qu profile {mq.HardwareId} {mq.Backend} {mq.RadioFamily}");
            Check(SameLaunch(BuildRadioLaunch(mq, 6, false, "", null, false, false),
                             "nekodrop-radio.exe", "6", "--width", "20", "--tx-window", "64", "--family", "qu"),
                  "manual qu launch args");
        }
        var mr = ManualProfile("PCI\\VEN_10EC&DEV_C852", "rtl8852ce");
        Check(mr is not null && mr.Backend == RadioBackendKind.Devourer && mr.RadioFamily == null &&
              mr.Capabilities == RealtekCaps, "manual rtl8852ce profile");
        var mrBe = ManualProfile("PCI\\VEN_10EC&DEV_B852", "rtl8852be");
        Check(mrBe is not null && mrBe.Backend == RadioBackendKind.Devourer && mrBe.RadioFamily == null &&
              mrBe.Capabilities == Rtl8852BeCaps, "manual rtl8852be profile");
        Check(MatchActive(@"PCI\VEN_10EC&DEV_B852&SUBSYS_54711A3B\4&1") is { Backend: RadioBackendKind.Devourer, FamilyName: "RTL8852BE" },
              "10EC:B852 is not active");
        Check(MatchActive(@"PCI\VEN_10EC&DEV_B85B&SUBSYS_88E3103C\4&1") is { Backend: RadioBackendKind.Devourer, FamilyName: "RTL8852BE" },
              "10EC:B85B is not active");
        var mm = ManualProfile("PCI\\VEN_14C3&DEV_7922", "mt7922");
        Check(mm is { Backend: RadioBackendKind.MtkRadio, RadioFamily: null }, "manual mt7922 profile");
        Check(ManualProfile("PCI\\VEN_10EC&DEV_C852", "qu") is null, "an Intel model accepted for a Realtek card");
        Check(ManualProfile("PCI\\VEN_10EC&DEV_C852", "be200") is null, "be200 model accepted for a Realtek card");
        Check(ManualProfile("PCI\\VEN_8086&DEV_2723", "nope") is null, "an unknown model accepted");
        Check(ManualProfile("USB\\VID_0BDA&PID_8812", "rtl8852ce") is null, "a USB device accepted");
        Check(ManualModels.Select(x => x.Key).Distinct().Count() == ManualModels.Count, "duplicate manual model keys");

        // Integrated BE201 uses its PCI ID for detection, with no --family override.
        var be201 = MatchActive(@"PCI\VEN_8086&DEV_A840");
        Check(be201 is { FamilyName: "BE201 (experimental)", RadioFamily: null } &&
              SameLaunch(BuildRadioLaunch(be201, 6, false, "", null, true, false),
                         "nekodrop-radio.exe", "6", "--width", "20"),
              "8086:A840 launch args must use PCI detection");
        Check(be201 is not null && EffectiveMode(NetMode.Concurrent, be201.Capabilities) == NetMode.Concurrent,
              "8086:A840 Concurrent changed");
        Check(be201 is not null &&
              SameLaunch(BuildRadioLaunch(be201, 149, false, "JP", @"C:\run\sta.conf", true, false),
                         "nekodrop-radio.exe", "149", "--width", "80", "--country", "JP",
                         "--sta-config", @"C:\run\sta.conf"),
              "8086:A840 concurrent launch args");
        // Every experimental option on: the radio takes the station ones, and neither it nor awdld gets high throughput
        // (the Bz/MLD radio has no A-MPDU sending to carry HE80).
        var be201All = be201 is null ? null : BuildRadioLaunch(be201, 149, false, "JP", @"C:\run\sta.conf", true, true, true, true, true);
        Check(be201All is not null &&
              SameLaunch(be201All, "nekodrop-radio.exe", "149", "--width", "80", "--country", "JP", "--sta-config", @"C:\run\sta.conf",
                         "--fast-unlock", "--coex-plan", "--bt-coex", "1") &&
              be201All.AwdlHe80Override is false,
              "8086:A840 experimental options");
        Check(be201 is not null &&
              RadioBackends.Get(be201.Backend).Supported(be201) ==
                  (RadioOptions.FastUnlock | RadioOptions.CoexPlan | RadioOptions.DataPlaneAccel | RadioOptions.StationWifi6),
              "8086:A840 supported options");
        Check(MatchActive(@"PCI\VEN_8086&DEV_43F0") is { } ax201 &&
              RadioBackends.Get(ax201.Backend).Supported(ax201) ==
                  (RadioOptions.FastUnlock | RadioOptions.CoexPlan | RadioOptions.HighThroughput | RadioOptions.DataPlaneAccel | RadioOptions.StationWifi6),
              "8086:43F0 supported options");
        Check(MatchActive(@"PCI\VEN_10EC&DEV_C852") is { } rtl852 &&
              RadioBackends.Get(rtl852.Backend).Supported(rtl852) == RadioOptions.HighThroughput, "10EC:C852 supported options");
        // Every card with every experimental option on: the launch carries only what its backend says it acts on.
        foreach (var p in ActiveProfiles)
        {
            var supported = RadioBackends.Get(p.Backend).Supported(p);
            var launch = BuildRadioLaunch(p, 149, false, "JP", @"C:\run\sta.conf", true, true, true, true, true);
            string id = $"{p.VendorId}:{p.DeviceId}";
            Check(supported.HasFlag(RadioOptions.FastUnlock) || !launch.Args.Contains("--fast-unlock"), $"{id} --fast-unlock without support");
            Check(supported.HasFlag(RadioOptions.CoexPlan) || !launch.Args.Contains("--coex-plan"), $"{id} --coex-plan without support");
            Check(supported.HasFlag(RadioOptions.HighThroughput) || (!launch.Args.Contains("--he80") && launch.AwdlHe80Override is false),
                  $"{id} high throughput without support");
            Check(p.Backend != RadioBackendKind.Iwx || supported.HasFlag(RadioOptions.HighThroughput) == launch.Args.Contains("--he80"),
                  $"{id} --he80 disagrees with its supported options");
        }
        // The MediaTek stations write their TAP frames on the threads sta.conf asks for; no card but the Intel ones is Wi-Fi 6 capable.
        Check(MatchActive(@"PCI\VEN_14C3&DEV_7902") is { } mt7902Profile &&
              RadioBackends.Get(mt7902Profile.Backend).Supported(mt7902Profile) == (RadioOptions.HighThroughput | RadioOptions.DataPlaneAccel) &&
              BuildRadioLaunch(mt7902Profile, 44, false, "JP", null, true, false, highThroughput: true).AwdlHe80Override is null,
              "14C3:7902 supported options");

        // Experimental Intel BE200 (8086:272B): active like the other cards, Concurrent & on demand, --family be200.
        const string be200 = "PCI\\VEN_8086&DEV_272B&SUBSYS_00F48086&REV_1A\\4&1";
        var be = MatchActive(be200);
        Check(be is { Active: true, Backend: RadioBackendKind.Iwx, VendorName: "Intel", RadioFamily: "be200" }, "8086:272B active profile");
        if (be is not null)
        {
            Check(!be.Capabilities.SupportsConcurrentWifi && be.Capabilities.StationOn24GHz &&
                  !be.Capabilities.SupportsFastSend && !be.Capabilities.SupportsAggregate &&
                  !be.Capabilities.SupportsKernelDriver && be.Capabilities.MinBarBytes == 0x2000,
                  "8086:272B capabilities");
            Check(EffectiveMode(NetMode.Concurrent, be.Capabilities) == NetMode.OnDemand, "8086:272B runs Concurrent on demand (#153)");
            Check(EffectiveMode(NetMode.OnDemand, be.Capabilities) == NetMode.OnDemand, "8086:272B OnDemand changed");
            Check(SameLaunch(BuildRadioLaunch(be, 6, false, "", null, true, false),
                             "nekodrop-radio.exe", "6", "--width", "20", "--family", "be200"),
                  "8086:272B on-demand launch args");
            Check(SameLaunch(BuildRadioLaunch(be, 149, false, "JP", @"C:\run\sta.conf", true, false),
                             "nekodrop-radio.exe", "149", "--width", "80", "--country", "JP",
                             "--sta-config", @"C:\run\sta.conf", "--family", "be200"),
                  "8086:272B concurrent launch args");
        }
        var mbe = ManualProfile(be200, "be200");
        if (mbe is null) fail.Add("manual be200 on 8086:272B refused");
        else
        {
            Check(mbe.Active && mbe.Backend == RadioBackendKind.Iwx && mbe.RadioFamily == "be200",
                  $"manual be200 profile {mbe.HardwareId} {mbe.Backend} {mbe.RadioFamily}");
            Check(!mbe.Capabilities.SupportsConcurrentWifi && mbe.Capabilities.StationOn24GHz &&
                  !mbe.Capabilities.SupportsFastSend && !mbe.Capabilities.SupportsAggregate &&
                  !mbe.Capabilities.SupportsKernelDriver && mbe.Capabilities.MinBarBytes == 0x2000,
                  "manual be200 capabilities");
            Check(EffectiveMode(NetMode.Concurrent, mbe.Capabilities) == NetMode.OnDemand, "be200 runs Concurrent on demand (#153)");
            Check(SameLaunch(BuildRadioLaunch(mbe, 149, false, "JP", @"C:\run\sta.conf", true, true, true, true),
                             "nekodrop-radio.exe", "149", "--width", "80", "--country", "JP",
                             "--sta-config", @"C:\run\sta.conf",
                             "--bt-coex", "1", "--family", "be200"),
                  "manual be200 launch args");
        }

        // Ethernet chips from the same vendors and Wi-Fi cards nekodrop does not know.
        foreach (var other in new[] { "PCI\\VEN_8086&DEV_15F3&SUBSYS_00008086\\1", "PCI\\VEN_10EC&DEV_8168&SUBSYS_00000000\\1",
                                      "PCI\\VEN_14C3&DEV_7927&SUBSYS_00000000\\1", "PCI\\VEN_8086&DEV_2729&SUBSYS_00908086\\1" })
        {
            Check(MatchActive(other) is null, $"{other} would be taken");
            Check(Classify(other) is null, $"{other} is classified");
        }

        // The vendor's driver is told from the proxy's, OEM repackages included.
        var i = ActiveProfiles[0];
        Check(!IsVendorProviderMatch(i, "winairdrop project"), "proxy provider matched as Intel's");
        Check(!IsVendorProviderMatch(i, "WinAirDrop Project"), "proxy provider (other case) matched as Intel's");
        Check(!IsVendorProviderMatch(i, ""), "empty provider matched");
        Check(IsVendorProviderMatch(i, "Intel"), "\"Intel\" not matched");
        Check(IsVendorProviderMatch(i, "Intel Corporation"), "\"Intel Corporation\" not matched");
        Check(IsVendorProviderMatch(i, "Killer"), "\"Killer\" not matched");
        Check(!IsVendorProviderMatch(i, "Realtek Semiconductor Corp."), "Realtek provider matched as Intel's");

        // The list itself.
        var dup = AllProfiles.GroupBy(p => p.VendorId + ":" + p.DeviceId).Where(g => g.Count() > 1).Select(g => g.Key).ToArray();
        Check(dup.Length == 0, "duplicate IDs: " + string.Join(", ", dup));
        foreach (var p in AllProfiles)
        {
            var key = $"{p.VendorId}:{p.DeviceId}";
            Check(IsHex4(p.VendorId) && p.VendorId == p.VendorId.ToUpperInvariant() &&
                  IsHex4(p.DeviceId) && p.DeviceId == p.DeviceId.ToUpperInvariant(), $"{key}: IDs must be four upper-case hex digits");
            Check(p.VendorName != "" && p.FamilyName != "" && p.ProxyInfName != "" && p.ProxyService != "" &&
                  p.ProxyProvider != "" && p.VendorProviderPatterns.Length > 0 && p.VendorProviderPatterns.All(s => s != ""),
                  $"{key}: empty field");
            Check(p.Capabilities.MinBarBytes > 0, $"{key}: no minimum BAR");
            Check(TryParsePciId(p.HardwareId, out var hv, out var hd) && hv == p.VendorId && hd == p.DeviceId,
                  $"{key}: hardware ID {p.HardwareId} does not parse back");
        }
        return fail;
    }
}
