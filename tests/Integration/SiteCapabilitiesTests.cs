namespace FsusBlog.V2.Integration.Tests;

public sealed class SiteCapabilitiesTests
{
    private const string PublicOrigin = "https://blog.example.test";

    private static string TempDist() => Path.Combine(Path.GetTempPath(), "fsusblog-cap-" + Guid.NewGuid().ToString("N"));
    private static IConfiguration BuildConfig(Dictionary<string, string?> values) => new ConfigurationBuilder().AddInMemoryCollection(values).Build();
    private static SiteCapabilities Resolve(Dictionary<string, string?> values, string? webDist = null) =>
        SiteCapabilities.Resolve(BuildConfig(values), webDist ?? TempDist());

    private static DirectoryInfo CreateSitePages(DirectoryInfo data)
    {
        var pages = Directory.CreateDirectory(Path.Combine(data.FullName, "site-pages"));
        foreach (var name in new[] { "about.md", "privacy.md", "guidelines.md", "copyright.md" })
            File.WriteAllText(Path.Combine(pages.FullName, name), "# " + name);
        return pages;
    }

    private static void WriteAppearanceFixture(DirectoryInfo data)
    {
        var appearance = Directory.CreateDirectory(Path.Combine(data.FullName, "appearance"));
        File.WriteAllText(Path.Combine(appearance.FullName, "appearance.json"), "{}");
    }

    private static void CheckAdminChannels(SiteCapabilities c, Action<bool> check) => Assert.All(
        [c.AdminInboxReplies, c.AdminInboxStatus, c.AdminInboxNotice, c.AdminInboxSharedRead, c.AdminInboxLive, c.AdminInboxActivityOrder, c.AdminCommentBatch], check);

    private static void CheckAdminArticleTools(SiteCapabilities c, Action<bool> check) =>
        Assert.All([c.AdminArticleRollback, c.AdminTagMetadata, c.AdminCategoryMetadata], check);

    [Fact]
    public void MinimalConfigActivatesZeroConfigDefaultsWithoutRequiringOptionalPrerequisites()
    {
        var c = Resolve([]);
        Assert.All(new object?[] { c.PublicSite.Origin, c.SitePasskey, c.PrivateMediaRoot, c.PublicMediaRoot, c.SitePagesRoot, c.AppearanceRoot, c.TrafficRegionsPath, c.TrafficOrigin }, Assert.Null);
        Assert.All([c.PublicCommentSubmissions, c.SignedInCommentReplies, c.PrivateInboxWrites, c.DocumentExportTasks, c.PublicHotArticles, c.LocalSearchCorpus, c.WideSearchCorpus, c.SiteConfigOverrideActive], Assert.True);
        Assert.Equal("server", c.PublicSearchMode);
        Assert.All([c.TrustLoopbackProxy, c.AdminEnabled, c.PrivateMediaResumable, c.ArticleReadProof, c.SiteTraffic, c.SiteTrafficReadable, c.ReaderRegistration, c.SitePersistentRefresh, c.SitePageEditor, c.SiteConfigEditor, c.OnlineAppearance], Assert.False);
        CheckAdminChannels(c, Assert.False);
        CheckAdminArticleTools(c, Assert.False);
    }

    [Fact]
    public void PublicOriginAutoInfersRpIdAndActivatesMatchingCapabilities()
    {
        var c = Resolve(new() { [PublicSiteConfiguration.OriginKey] = PublicOrigin });
        Assert.Equal((PublicOrigin, new Uri(PublicOrigin), "blog.example.test", true, new Uri(PublicOrigin)),
            (c.PublicSite.Origin, c.SitePasskey?.Origin, c.SitePasskey?.RpId, c.AdminEnabled, c.TrafficOrigin));
        Assert.All([c.ArticleReadProof, c.SiteTraffic, c.SiteTrafficReadable, c.ReaderRegistration, c.SitePersistentRefresh, c.SitePageEditor, c.SiteConfigEditor], Assert.True);
        CheckAdminChannels(c, Assert.True);
        CheckAdminArticleTools(c, Assert.True);
        Assert.All([c.PrivateMediaResumable, c.OnlineAppearance], Assert.False);
    }

    [Fact]
    public void SinglePublicOriginAutoDerivesPasskeyAndSupportsExplicitAdminDisable()
    {
        using var directories = new SiteFixtureDirectories("fsusblog-single-origin-", "fsusblog-single-dist-");
        var (root, webDist) = directories.Paths;
        CreateSitePages(root);
        WriteAppearanceFixture(root);

        var c = Resolve(new() { [SiteCapabilities.DataDirSetting] = root.FullName, [PublicSiteConfiguration.OriginKey] = PublicOrigin }, webDist.FullName);
        var blogUri = new Uri(PublicOrigin);
        Assert.Equal((PublicOrigin, blogUri, "blog.example.test", true),
            (c.PublicSite.Origin, c.SitePasskey?.Origin, c.SitePasskey?.RpId, c.AdminEnabled));
        Assert.All([c.ReaderRegistration, c.SitePersistentRefresh, c.AdminInboxReplies, c.AdminCommentBatch, c.SitePageEditor, c.SiteConfigEditor, c.OnlineAppearance], Assert.True);
        CheckAdminArticleTools(c, Assert.True);

        var publicOnly = Resolve(new()
        {
            [SiteCapabilities.DataDirSetting] = root.FullName, [PublicSiteConfiguration.OriginKey] = PublicOrigin, [SiteCapabilities.AdminEnabledSetting] = "false",
        }, webDist.FullName);
        Assert.Equal(blogUri, publicOnly.SitePasskey?.Origin);
        Assert.False(publicOnly.AdminEnabled);
        Assert.All([publicOnly.AdminInboxReplies, publicOnly.AdminCommentBatch, publicOnly.SitePageEditor, publicOnly.SiteConfigEditor, publicOnly.OnlineAppearance], Assert.False);
        CheckAdminArticleTools(publicOnly, Assert.False);
    }

    [Fact]
    public void DataDirAutoProvisionsMediaAndDiscoversOptionalSubdirectories()
    {
        using var directories = new SiteFixtureDirectories("fsusblog-datadir-", "fsusblog-dist-");
        var (root, webDist) = directories.Paths;
        Directory.CreateDirectory(Path.Combine(root.FullName, "appearance"));
        Dictionary<string, string?> cfg = new()
        {
            [SiteCapabilities.DataDirSetting] = root.FullName, [PublicSiteConfiguration.OriginKey] = PublicOrigin,
        };
        var initial = Resolve(cfg, webDist.FullName);
        Assert.Equal((Path.Combine(root.FullName, "private-media"), Path.Combine(root.FullName, "public-media")),
            (initial.PrivateMediaRoot, initial.PublicMediaRoot));
        Assert.All([Directory.Exists(initial.PrivateMediaRoot), Directory.Exists(initial.PublicMediaRoot), initial.PrivateMediaResumable, initial.SitePageEditor], Assert.True);
        Assert.All(new object?[] { initial.SitePagesRoot, initial.AppearanceRoot, initial.TrafficRegionsPath }, Assert.Null);
        Assert.False(initial.OnlineAppearance);

        var pages = CreateSitePages(root);
        File.WriteAllText(Path.Combine(root.FullName, "appearance", "appearance.json"), "{}");
        var regionsFile = Path.Combine(root.FullName, "traffic-regions.json");
        File.WriteAllText(regionsFile, "[]");

        var discovered = Resolve(cfg, webDist.FullName);
        Assert.Equal((pages.FullName, Path.Combine(root.FullName, "appearance"), regionsFile),
            (discovered.SitePagesRoot, discovered.AppearanceRoot, discovered.TrafficRegionsPath));
        Assert.All([discovered.SitePageEditor, discovered.OnlineAppearance], Assert.True);
    }

    [Fact]
    public void ExplicitFalseAndEmptyOverridesStayStrictlyFailClosed()
    {
        using var directories = new SiteFixtureDirectories("fsusblog-datadir-off-", "fsusblog-dist-off-");
        var (root, webDist) = directories.Paths;
        CreateSitePages(root);
        WriteAppearanceFixture(root);

        var c = Resolve(new()
        {
            [SiteCapabilities.DataDirSetting] = root.FullName, [PublicSiteConfiguration.OriginKey] = PublicOrigin,
            ["FSUSBLOG_PASSKEY_ORIGIN"] = "", [MediaEndpoints.StorageSetting] = "",
            ["FSUSBLOG_SITE_PAGES"] = "", [AppearanceAssets.RootSetting] = "", [SiteCapabilities.PublicCommentsSetting] = "false",
            [CommentReplies.Setting] = "false", [InboxWriteEndpoints.Setting] = "false", [DocumentExportEndpoints.Setting] = "false",
            [PublicHotArticles.Setting] = "false", [WideSearchCorpusEndpoints.Setting] = "false",
            [SiteCapabilities.PublicSearchModeSetting] = "local", [ArticleReadEndpoints.Setting] = "false",
            [SiteTraffic.EnabledSetting] = "false", [AdminInboxEndpoints.ReplySetting] = "false",
            [AdminInboxEndpoints.StatusSetting] = "false", [AdminInboxEndpoints.NoticeSetting] = "false",
            [AdminInboxEndpoints.SharedReadSetting] = "false", [AdminInboxEndpoints.LiveSetting] = "false",
            [InboxActivityFence.Setting] = "false", [AdminModerationBatchEndpoints.Setting] = "false",
            [AdminArticleRollbackEndpoints.Setting] = "false", [AdminTagMetadataEndpoints.Setting] = "false",
            [AdminTagMetadataEndpoints.CategorySetting] = "false", [SitePages.EditorSetting] = "false",
            [PublicSiteConfiguration.EditorSetting] = "false",
        }, webDist.FullName);

        Assert.All(new object?[] { c.SitePasskey, c.PrivateMediaRoot, c.PublicMediaRoot, c.SitePagesRoot, c.AppearanceRoot }, Assert.Null);
        Assert.Equal("local", c.PublicSearchMode);
        Assert.All([c.AdminEnabled, c.PublicCommentSubmissions, c.SignedInCommentReplies, c.PrivateInboxWrites, c.DocumentExportTasks, c.PublicHotArticles, c.WideSearchCorpus,
            c.PrivateMediaResumable, c.ArticleReadProof, c.SiteTraffic, c.SiteTrafficReadable, c.ReaderRegistration, c.SitePersistentRefresh, c.SitePageEditor, c.OnlineAppearance], Assert.False);
        CheckAdminChannels(c, Assert.False);
        CheckAdminArticleTools(c, Assert.False);
    }

    [Fact]
    public void InvalidValuesAndExplicitTrueWithoutPrerequisitesFailFast()
    {
        var webDist = TempDist();
        foreach (var settings in new (string Key, string? Value)[][]
        {
            [(PublicHotArticles.Setting, "maybe")],
            [(SiteCapabilities.LocalSearchCorpusSetting, "maybe")],
            [(SiteCapabilities.AdminEnabledSetting, "maybe")],
            [(SiteCapabilities.AdminEnabledSetting, "true")],
            [(PublicSiteConfiguration.OriginKey, PublicOrigin), ("FSUSBLOG_PASSKEY_ORIGIN", ""), (SiteCapabilities.AdminEnabledSetting, "true")],
            [(SiteCapabilities.PublicSearchModeSetting, "local"), (SiteCapabilities.LocalSearchCorpusSetting, "false")],
            [(ArticleReadEndpoints.Setting, "true")],
            [(SiteTraffic.EnabledSetting, "true")],
            [(SiteCapabilities.ReaderRegistrationSetting, "true")],
            [(PublicSiteConfiguration.OriginKey, PublicOrigin), ("FSUSBLOG_PASSKEY_ORIGIN", ""), (SiteCapabilities.ReaderRegistrationSetting, "true")],
            [(AdminArticleRollbackEndpoints.Setting, "true")],
            [(AdminTagMetadataEndpoints.Setting, "true")],
            [(AdminTagMetadataEndpoints.CategorySetting, "true")],
            [("FSUSBLOG_PASSKEY_ORIGIN", PublicOrigin), ("FSUSBLOG_PASSKEY_RP_ID", "other.example.test")],
            [(SiteCapabilities.DataDirSetting, webDist)],
            [(SiteCapabilities.AdminEnabledSetting, "false"), (PublicSiteConfiguration.OriginKey, PublicOrigin), (SitePages.EditorSetting, "true")],
            [(PublicSiteConfiguration.OriginKey, PublicOrigin), (AppearanceAssets.OnlineSetting, "true")],
        })
            Assert.Throws<InvalidOperationException>(() => Resolve(settings.ToDictionary(item => item.Key, item => item.Value), webDist));
    }

    [Fact]
    public void LoopbackPasskeyOriginActivatesLocalEditingCapabilities()
    {
        using var directories = new SiteFixtureDirectories("fsusblog-loopback-admin-", "fsusblog-loopback-dist-");
        var (root, webDist) = directories.Paths;
        CreateSitePages(root);
        WriteAppearanceFixture(root);

        var capabilities = Resolve(new() { [SiteCapabilities.DataDirSetting] = root.FullName, ["FSUSBLOG_PASSKEY_ORIGIN"] = "http://localhost:5173" }, webDist.FullName);
        Assert.Equal((new Uri("http://localhost:5173"), "localhost", true), (capabilities.SitePasskey?.Origin, capabilities.SitePasskey?.RpId, capabilities.AdminEnabled));
        Assert.All([capabilities.AdminTagMetadata, capabilities.AdminCategoryMetadata, capabilities.AdminArticleRollback,
            capabilities.SitePageEditor, capabilities.SiteConfigEditor, capabilities.OnlineAppearance, capabilities.SiteTrafficReadable], Assert.True);
        Assert.False(capabilities.SiteTraffic);
        Assert.Null(capabilities.TrafficOrigin);

        var disabledTraffic = Resolve(new() { [SiteCapabilities.DataDirSetting] = root.FullName, ["FSUSBLOG_PASSKEY_ORIGIN"] = "http://localhost:5173", [SiteTraffic.EnabledSetting] = "false" }, webDist.FullName);
        Assert.All([disabledTraffic.SiteTraffic, disabledTraffic.SiteTrafficReadable], Assert.False);

        Assert.Throws<InvalidOperationException>(() => Resolve(new() { [SiteCapabilities.DataDirSetting] = root.FullName, ["FSUSBLOG_PASSKEY_ORIGIN"] = "http://localhost:5173", [SiteTraffic.EnabledSetting] = "true" }, webDist.FullName));
    }

    [Fact]
    public async Task MigrateInitSecretsOutputsThreeDistinctValidCryptographicKeys()
    {
        var result = await FixtureProcess.Run(FixtureProcess.Cli(null, null, "init-secrets"), CancellationToken.None);
        Assert.Equal((0, ""), (result.Code, result.Error));

        var parsed = result.Output.Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries)
            .Select(line => { var split = line.IndexOf('='); Assert.True(split > 0, $"Unexpected line: {line}"); return (line[..split], line[(split + 1)..]); })
            .ToDictionary(pair => pair.Item1, pair => (string?)pair.Item2, StringComparer.Ordinal);
        Assert.Equal((3, 3), (parsed.Count, parsed.Values.Distinct(StringComparer.Ordinal).Count()));
        Assert.All(["FSUSBLOG_TOTP_KEY_HEX", "FSUSBLOG_RECOVERY_KEY_PEPPER_HEX", "FSUSBLOG_SUBSCRIPTION_HMAC_KEY"],
            key => Assert.Equal(64, parsed[key]!.Length));

        var config = BuildConfig(parsed);
        Assert.NotNull(TotpSecret.Read(config));
        Assert.NotNull(RecoveryKeySecret.Read(config));
        Assert.NotNull(SubscriptionIdentity.Read(parsed["FSUSBLOG_SUBSCRIPTION_HMAC_KEY"]));
    }

    private static async Task<HttpResponseMessage> SendHttps(HttpClient client, HttpMethod method, string route,
        string clientIp, CancellationToken ct, string? cookie = null, string host = "blog.example.test")
    {
        using var req = new HttpRequestMessage(method, route);
        SiteAedsFixture.ForwardHttps(req, host, clientIp);
        if (cookie is not null) req.Headers.Add("Cookie", cookie);
        return await client.SendAsync(req, ct);
    }

    [PostgresFact]
    public async Task ZeroConfigBootActivatesCapabilitiesAndExplicitFalseOverridesStayFailClosed()
    {
        if (OperatingSystem.IsWindows()) return;
        await using var fixture = await ScratchDatabase.CreateTimed(out var ct);
        var (_, readerToken, _) = await fixture.SignInSiteUser("cap-reader", ct, minutes: 5);
        using var dataDir = MediaFixture.OwnedTempDirectory("fsusblog-cap-data-");

        const string clientIp = "198.51.100.10";
        Task<HttpResponseMessage> HttpsSend(HttpClient client, HttpMethod method, string route, string? cookie = null, string host = "blog.example.test") =>
            SendHttps(client, method, route, clientIp, ct, cookie, host);

        await using (var enabled = await SiteAedsFixture.StartForwardedSite(fixture, PublicOrigin, clientIp, ct,
            (SiteCapabilities.DataDirSetting, dataDir.FullName)))
        {
            Assert.All(["private-media", "public-media"], dir => Assert.True(Directory.Exists(Path.Combine(dataDir.FullName, dir))));
            var html = await OkString(HttpsSend(enabled.Client, HttpMethod.Get, "/"), ct);
            Assert.All([PublicHotArticles.PageMarker, ArticleReadEndpoints.PageMarker, DocumentExportEndpoints.Marker],
                marker => Assert.Contains(marker, html, StringComparison.Ordinal));
            Assert.DoesNotContain("fsus-public-search-mode", html, StringComparison.Ordinal);

            foreach (var route in new[] { WireRoutes.PasskeyAvailability, "/api/v2/identity/reader-registration/status.aeds", WireRoutes.SiteRefreshAvailability })
                await CheckStatusAsync(OK, HttpsSend(enabled.Client, HttpMethod.Get, route));

            var hotRoute = WireRoutes.PublicArticleHot.Replace("{size}", "10");
            HttpStatusCode hotStatus = ServiceUnavailable;
            for (var attempt = 0; attempt < 40 && hotStatus == ServiceUnavailable; attempt++)
            {
                using var resp = await HttpsSend(enabled.Client, HttpMethod.Get, hotRoute);
                hotStatus = resp.StatusCode;
                if (hotStatus == ServiceUnavailable) await Task.Delay(50, ct);
            }
            Assert.Equal(OK, hotStatus);

            using (var resp = Ok(await HttpsSend(enabled.Client, HttpMethod.Get, WireRoutes.InboxWriteAvailability, $"{ServerHttp.HttpsSessionCookie}={readerToken}")))
                Assert.Equal("1", Assert.Single(resp.Headers.GetValues(WireHeaders.InboxWriteEnabled)));
            await CheckStatusAsync(OK, HttpsSend(enabled.Client, HttpMethod.Get, "/admin"));
        }

        await using (var disabled = await SiteAedsFixture.StartForwardedSite(fixture, PublicOrigin, clientIp, ct,
            ("FSUSBLOG_PASSKEY_ORIGIN", ""), (PublicHotArticles.Setting, "false"), (ArticleReadEndpoints.Setting, "false"),
            (DocumentExportEndpoints.Setting, "false"), (SiteCapabilities.PublicCommentsSetting, "false"),
            (InboxWriteEndpoints.Setting, "false"), (WideSearchCorpusEndpoints.Setting, "false"),
            (SiteTraffic.EnabledSetting, "false"), (SiteCapabilities.PublicSearchModeSetting, "local")))
        {
            var html = await OkString(HttpsSend(disabled.Client, HttpMethod.Get, "/"), ct);
            Assert.All([PublicHotArticles.PageMarker, ArticleReadEndpoints.PageMarker, DocumentExportEndpoints.Marker],
                marker => Assert.DoesNotContain(marker, html, StringComparison.Ordinal));
            Assert.Contains("name=\"fsus-public-search-mode\" content=\"local\"", html, StringComparison.Ordinal);

            foreach (var route in new[] { WireRoutes.PasskeyAvailability, "/api/v2/identity/reader-registration/status.aeds",
                WireRoutes.SiteRefreshAvailability, WireRoutes.PublicArticleHot.Replace("{size}", "10"), WireRoutes.PublicSearchWideManifest })
                await CheckStatusAsync(NotFound, HttpsSend(disabled.Client, HttpMethod.Get, route));

            using (var resp = Ok(await HttpsSend(disabled.Client, HttpMethod.Get, WireRoutes.InboxWriteAvailability, $"{ServerHttp.HttpsSessionCookie}={readerToken}")))
                Assert.Equal("0", Assert.Single(resp.Headers.GetValues(WireHeaders.InboxWriteEnabled)));
            await CheckStatusAsync(NotFound, HttpsSend(disabled.Client, HttpMethod.Post, WireRoutes.InboxCreatePowChallenge));
        }
    }

    [PostgresFact]
    public async Task UnifiedSingleOriginUsesUnifiedCookieAndRoleIsolationOnSameHost()
    {
        if (OperatingSystem.IsWindows()) return;
        await using var fixture = await ScratchDatabase.CreateTimed(out var ct);
        var (_, readerToken, _) = await fixture.SignInSiteUser("single-origin-reader", ct, minutes: 5);
        var (_, adminToken, _) = await fixture.AdminAsync("single-origin-admin", 10, [1], [2]);

        const string clientIp = "198.51.100.20";
        var readerCookie = $"{ServerHttp.HttpsSessionCookie}={readerToken}";
        var adminCookie = $"{ServerHttp.HttpsSessionCookie}={adminToken}";

        Task<byte[]> ExpectGet(HttpClient client, string path, HttpStatusCode status, string? cookie = null, string host = "blog.example.test") =>
            ExpectBytes(status, SendHttps(client, HttpMethod.Get, path, clientIp, ct, cookie, host), ct);

        await using (var server = await SiteAedsFixture.StartForwardedSite(fixture, PublicOrigin, clientIp, ct))
        {
            await ExpectGet(server.Client, "/", OK);
            await ExpectGet(server.Client, "/admin", OK);
            await ExpectGet(server.Client, "/admin", NotFound, host: "other.example.test");

            using (var readerResp = Ok(await SendHttps(server.Client, HttpMethod.Get, WireRoutes.Session, clientIp, ct, readerCookie)))
            {
                var readerSession = Wire.DecodeSession(await readerResp.Content.ReadAsByteArrayAsync(ct));
                Assert.Equal(("single-origin-reader", false), (readerSession.Name, readerSession.CanAuthor));
                Assert.False(readerResp.Headers.Contains(WireHeaders.AdminPermissionSession));
            }
            using (var adminResp = Ok(await SendHttps(server.Client, HttpMethod.Get, WireRoutes.Session, clientIp, ct, adminCookie)))
            {
                var adminSession = Wire.DecodeSession(await adminResp.Content.ReadAsByteArrayAsync(ct));
                Assert.Equal(("single-origin-admin", true), (adminSession.Name, adminSession.CanAuthor));
                Assert.True(adminResp.Headers.Contains(WireHeaders.AdminPermissionSession));
            }

            var authorSession = Wire.DecodeSession(await ExpectGet(server.Client, WireRoutes.AuthoringSession, OK, adminCookie));
            Assert.Equal(("single-origin-admin", true), (authorSession.Name, authorSession.CanAuthor));
            await ExpectGet(server.Client, WireRoutes.AuthoringSession, Unauthorized, readerCookie);
            await ExpectGet(server.Client, WireRoutes.AuthoringSession, NotFound, adminCookie, "other.example.test");

            Assert.Equal("single-origin-admin", Wire.DecodeAdminSessionSnapshot(await ExpectGet(server.Client, WireRoutes.AdminSession, OK, adminCookie)).Handle);
            await ExpectGet(server.Client, WireRoutes.AdminSession, Unauthorized, readerCookie);
        }

        await using (var publicOnly = await SiteAedsFixture.StartForwardedSite(fixture, PublicOrigin, clientIp, ct, (SiteCapabilities.AdminEnabledSetting, "false")))
        {
            await ExpectGet(publicOnly.Client, "/", OK);
            using (var adminResp = Ok(await SendHttps(publicOnly.Client, HttpMethod.Get, WireRoutes.Session, clientIp, ct, adminCookie)))
            {
                var session = Wire.DecodeSession(await adminResp.Content.ReadAsByteArrayAsync(ct));
                Assert.Equal(("single-origin-admin", false), (session.Name, session.CanAuthor));
                Assert.False(adminResp.Headers.Contains(WireHeaders.AdminPermissionSession));
            }
            foreach (var blocked in new[] { "/admin", WireRoutes.AdminSession, WireRoutes.AuthoringSession })
                await ExpectGet(publicOnly.Client, blocked, NotFound, adminCookie);
        }
    }

    [Fact]
    public async Task ExplicitAdminClosureDisablesAdminCapabilitiesAndDomainStoresConstructWithoutPasskeyConfig()
    {
        var c = Resolve(new()
        {
            [PublicSiteConfiguration.OriginKey] = PublicOrigin, [SiteCapabilities.AdminEnabledSetting] = "false",
        });
        Assert.False(c.AdminEnabled);
        Assert.All([c.AdminArticleRollback, c.AdminCommentBatch, c.AdminInboxReplies, c.AdminTagMetadata, c.AdminCategoryMetadata], Assert.False);

        await using var dataSource = NpgsqlDataSource.Create("Host=127.0.0.1;Port=5432;Username=postgres;Database=postgres");
        var gate = new AdminSessionGate(dataSource, null);
        var stepUp = new AdminStepUpService(gate);
        _ = new object[]
        {
            new AdminOperationsStore(gate), new AdminSignInHistoryStore(gate), new AdminCommentQueueStore(gate),
            new AdminCommentHistoryStore(gate), new AdminTaxonomyStore(gate), new AdminTagMetadataStore(gate),
            new AdminInboxStore(gate), new AdminInboxReadStore(gate), new AdminInboxActivityStore(gate),
            new AdminInboxReplyStore(gate), new AdminInboxStatusStore(gate), new AdminInboxNoticeStore(gate),
            new AdminSitePageStore(gate), new AdminAppearanceStore(gate, stepUp), new AdminModerationStore(gate, stepUp),
            new AdminModerationBatchStore(gate, stepUp), new AdminCommentAppealStore(gate, stepUp), new AdminCommentRiskStore(gate, stepUp),
            new AdminArticleRollbackStore(gate, stepUp), new AdminArticleArchiveStore(gate, stepUp),
            new AdminArticleTrashRestoreStore(gate, stepUp), new AdminArticleTrashPublicationStore(gate, stepUp),
            new AdminArticleTrashPurgeStore(gate, stepUp),
        };

        await Assert.ThrowsAsync<InvalidOperationException>(() =>
            stepUp.BeginModerationStepUp("session", new AdminModerationIntent(1, 1, 0, 1, "test"), CancellationToken.None));
        await Assert.ThrowsAsync<InvalidOperationException>(() =>
            stepUp.CompleteModerationStepUp("session", new PasskeyLoginRequest("token", "id", [], [], [], [], [], false), CancellationToken.None));
    }

    private sealed class SiteFixtureDirectories(string dataPrefix, string webPrefix) : IDisposable
    {
        internal (DirectoryInfo Data, DirectoryInfo Web) Paths { get; } =
            (Directory.CreateTempSubdirectory(dataPrefix), Directory.CreateTempSubdirectory(webPrefix));

        public void Dispose()
        {
            Directory.Delete(Paths.Data.FullName, recursive: true);
            Directory.Delete(Paths.Web.FullName, recursive: true);
        }
    }
}
