namespace FsusBlog.V2.Server;

internal static class ServerEndpoints
{
    internal static async Task MapAsync(WebApplication app, ServerBootstrapContext bootstrap)
    {
        var capabilities = bootstrap.Capabilities;
        var publications = app.Services.GetRequiredService<Publications>();
        var lease = app.Services.GetRequiredService<InstanceLease>();
        var sessionCookie = ServerHttp.SessionCookieName(capabilities);

        MapSiteAndCommunicationEndpoints(app, bootstrap, sessionCookie);
        MapMediaEndpoints(app, bootstrap, publications, sessionCookie);
        await MapPublicContentEndpointsAsync(app, bootstrap, publications, lease, sessionCookie);
        MapAuthoringEndpoints(app, capabilities, publications, sessionCookie);
        MapCommentsAndAdministrationEndpoints(app, capabilities, publications, lease, sessionCookie);
        PageShellEndpoints.Map(app, publications, bootstrap.PublicMediaEnabled);
    }

    private static void MapSiteAndCommunicationEndpoints(WebApplication app, ServerBootstrapContext bootstrap, string sessionCookie)
    {
        var capabilities = bootstrap.Capabilities;
        bootstrap.Appearance?.Map(app);
        PasskeyEndpoints.Map(app, sessionCookie, capabilities);
        SiteSessionEndpoints.Map(app, sessionCookie, capabilities.SitePersistentRefresh);
        SiteDisplayNameEndpoints.Map(app, sessionCookie);
        InboxEndpoints.Map(app, sessionCookie, capabilities);
        InboxStreamEndpoints.Map(app, sessionCookie);
        IdentitySessionEndpoints.Map(app, sessionCookie, capabilities, bootstrap.Appearance);
    }

    private static void MapMediaEndpoints(WebApplication app, ServerBootstrapContext bootstrap, Publications publications, string authorCookie)
    {
        var capabilities = bootstrap.Capabilities;
        if (app.Services.GetService<MediaStore>() is not null)
        {
            MediaEndpoints.Map(app, authorCookie, capabilities);
            MediaUploadEndpoints.Map(app, authorCookie, capabilities);
            ArticleMediaEndpoints.Map(app, authorCookie, bootstrap.PublicMediaEnabled);
        }
        if (app.Services.GetService<PublishedMediaStore>() is { } publishedMedia)
            PublishedMediaEndpoints.Map(app, authorCookie, publications, publishedMedia);
    }

    private static async Task MapPublicContentEndpointsAsync(WebApplication app, ServerBootstrapContext bootstrap,
        Publications publications, InstanceLease lease, string authorCookie)
    {
        var capabilities = bootstrap.Capabilities;
        TaxonomyEndpoints.Map(app,
            ctx => ServerHttp.Snapshot(ctx, publications),
            (ctx, snapshot) => ServerHttp.RequireCurrentSnapshot(ctx, publications, snapshot),
            ServerHttp.Query, ServerHttp.ReadListCursor, authorCookie, ServerHttp.ReadFrame);
        app.Services.GetRequiredService<SitePages>().Map(app);
        bootstrap.IntegrityKeys.Map(app);
        await LegacyReleaseResponsibility.MapAsync(app, publications, lease);
        app.Services.GetService<PublicationProofs>()?.Map(app, bootstrap.CheckpointArchive);
        bootstrap.CheckpointArchive?.Map(app);
        capabilities.PublicSite.Map(app);
        if (capabilities.Subscription is { } subscription)
            SubscriptionEndpoints.Map(app, subscription, capabilities.PublicSite.Origin!);
        if (capabilities.ArticleReadProof)
            ArticleReadEndpoints.Map(app, capabilities.PublicSite.Origin!, publications);
        DistributionEndpoints.Map(app, publications, app.Services.GetRequiredService<DistributionSettings>());
        PublicReadEndpoints.Map(app, capabilities, publications, bootstrap.PublicMediaEnabled);
    }

    private static void MapAuthoringEndpoints(WebApplication app, SiteCapabilities capabilities,
        Publications publications, string authorCookie)
    {
        CanvasEndpoints.Map(app, authorCookie);
        PropertyEndpoints.Map(app, authorCookie);
        AuthorTextSearchEndpoints.Map(app, authorCookie);
        SavedViewEndpoints.Map(app, authorCookie);
        AuthoringWorkspaceEndpoints.Map(app, authorCookie);
        AuthorRecentOpenEndpoints.Map(app, authorCookie);
        var draftMutations = new DraftMutationRoutes(app, authorCookie);
        RevisionHistoryEndpoints.Map(app, authorCookie, draftMutations);
        draftMutations.MapRights();
        ArticleInventoryEndpoints.Map(app, authorCookie);
        draftMutations.MapSchedule();
        MarkdownExportEndpoints.Map(app, authorCookie, capabilities.PdfExport);
        if (capabilities.DocumentExportTasks)
            DocumentExportEndpoints.Map(app, authorCookie, capabilities.PdfExport);
        capabilities.PluginPreview?.Map(app, authorCookie);
        AuthorArticleEndpoints.Map(app, authorCookie, publications);
    }

    private static void MapCommentsAndAdministrationEndpoints(WebApplication app, SiteCapabilities capabilities,
        Publications publications, InstanceLease lease, string sessionCookie)
    {
        var commentRoutes = CommentReadEndpoints.Map(app, publications, sessionCookie,
            lease.RootCommentPowPolicyInstalled, capabilities);
        if (capabilities.AdminEnabled)
            AdminIdentityEndpoints.Map(app, capabilities, sessionCookie, commentRoutes);
        CommentAuthorDeleteEndpoints.Map(app, sessionCookie);
    }
}
