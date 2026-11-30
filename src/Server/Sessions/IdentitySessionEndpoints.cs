namespace FsusBlog.V2.Server.Sessions;

internal static class IdentitySessionEndpoints
{
    internal static void Map(WebApplication app, string sessionCookie, SiteCapabilities capabilities, AppearanceAssets? appearance)
    {
        // Owner access tickets provision the first Passkey; they are not a public sign-in method.
        app.MapPost(WireRoutes.SignIn, (HttpContext ctx) =>
            ServerHttp.Error(ctx, 401, "Sign in with a Passkey.", "passkey_required"))
            .RequireRateLimiting("sign-in");

        app.MapGet(WireRoutes.Session, async (HttpContext ctx, Store store, CancellationToken ct) =>
        {
            var token = ctx.Request.Cookies[sessionCookie];
            return await store.WithSession(token, false, async (db, tx, actor) =>
            {
                var digest = Store.TokenDigest(token)!;
                if (capabilities.SitePersistentRefresh && await SiteRefreshStore.FindCurrentFamily(db, tx, digest, ct) is { } family)
                {
                    ctx.Response.Headers[WireHeaders.SiteRefresh] = "persistent";
                    ctx.Response.Headers[WireHeaders.SiteSessionContinuity] = SiteSessions.Continuity(actor.Id, family);
                }
                var canAuthor = actor.CanAuthor && capabilities.AdminEnabled;
                if (canAuthor)
                {
                    ctx.Response.Headers[WireHeaders.AdminPermissionSession] = AdminSessionGate.PermissionBinding(digest);
                    if (appearance is { Online: true }) ctx.Response.Headers[WireHeaders.AdminAppearanceEnabled] = "1";
                    if (capabilities.SiteConfigEditor) ctx.Response.Headers[WireHeaders.AdminSiteConfigEnabled] = "1";
                }
                return ServerHttp.SessionResponse(ctx, actor, token!, canAuthor);
            }, ct);
        });

        app.MapCommandGet(WireRoutes.AuthoringSession, (HttpContext ctx, Store store, CancellationToken ct) =>
        {
            var token = ctx.Request.Cookies[sessionCookie];
            return store.WithSession(token, true, (_, _, actor) => Task.FromResult(ServerHttp.SessionResponse(ctx, actor, token!)), ct);
        });

        app.MapCommandPost(WireRoutes.SignOut, async (HttpContext ctx, Store store, CancellationToken ct) =>
        {
            await store.SignOut(ctx.Request.Cookies[sessionCookie], ct);
            ctx.Response.Cookies.Delete(sessionCookie, ServerHttp.CookieSettings(ctx));
            if (capabilities.SitePersistentRefresh)
                SiteRefreshEndpoints.ClearRefreshCookie(ctx);
            return ServerHttp.EmptyFrame();
        });
    }
}
