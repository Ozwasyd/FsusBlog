using System.Security.Cryptography;

namespace FsusBlog.V2.Integration.Tests;

public sealed class AdminArticleTrashPurgePostgresTests
{
    [PostgresFact]
    public async Task HardDeletePurgesNeverPublishedDraftAndBlocksWhenReferencedByCanvas()
    {
        await using var fixture = await ScratchDatabase.CreateTimed(out var ct, TimeSpan.FromSeconds(45));
        var admin = await fixture.AdminAsync("trash-purge-admin", minutes: 5, ct: ct);
        var otherAdmin = await fixture.AdminAsync("trash-purge-other", minutes: 5, ct: ct);
        var reader = await fixture.SignIn("trash-purge-reader", ct, canAuthor: false, minutes: 5);
        await fixture.Exec("""
            insert into public.category(id,name) values(51,'Purge category');
            insert into public.tag(id,name) values(91,'Purge tag');
            """);

        int draftId;
        long deletedRevision;
        Guid mediaId = Guid.NewGuid();
        var settings = new Dictionary<string, string>
        {
            ["FSUSBLOG_PUBLIC_ORIGIN"] = "https://blog.example.test",
            ["FSUSBLOG_PASSKEY_ORIGIN"] = ServerProcess.DefaultAdminOrigin,
        };

        await using (var server = await ServerProcess.Start(fixture.ConnectionString, ct, settings))
        {
            var client = server.Client;
            var created = Wire.DecodeDraft(await PostAuthor(client, WireRoutes.Save,
                Wire.EncodeArticleCommand(new(0, 0, Guid.NewGuid(), "Disposable draft", "First draft body")), admin.Token, ct));
            draftId = created.Id;
            var edited = Wire.DecodeDraft(await PostAuthor(client, WireRoutes.Save,
                Wire.EncodeArticleCommand(new(draftId, created.Revision, Guid.NewGuid(), "Disposable draft v2", "Second draft body with searchable keywords")), admin.Token, ct));
            var taxonomy = Wire.DecodeDraftTaxonomy(await PostAuthor(client, WireRoutes.TaxonomyAssignment,
                Wire.EncodeTaxonomyAssignment(new(draftId, edited.Revision, Guid.NewGuid(), 51, [91])), admin.Token, ct));
            var schedule = Wire.DecodeArticleSchedule(await PostAuthor(client, WireRoutes.DraftScheduleCommand,
                Wire.EncodeArticleScheduleCommand(new(draftId, taxonomy.Revision, Guid.NewGuid(), DateTimeOffset.UtcNow.AddHours(2).ToUnixTimeMilliseconds())), admin.Token, ct));
            var definition = new PropertyDefinitionCommand(1, Guid.NewGuid(), Guid.NewGuid(), 0, 0, "purge_note", "Purge Note");
            Wire.DecodePropertyCommandReceipt(await PostAuthor(client, WireRoutes.PropertyDefinitionCommand,
                Wire.EncodePropertyDefinitionCommand(definition), admin.Token, ct));
            Wire.DecodePropertyCommandReceipt(await PostAuthor(client, WireRoutes.PropertyTextCommand,
                Wire.EncodePropertyTextCommand(new(draftId, schedule.Revision, 1, 0, definition.DefinitionId, 1, Guid.NewGuid(), false, "Private note")), admin.Token, ct));

            // Seed dependent authoring rows: private media + cover, author text index, recent open, and rights.
            var siteId = await fixture.Scalar<Guid>("select site_id from public.authoring_recovery_site");
            var hash = SHA256.HashData("purge-media-bytes"u8);
            await fixture.Exec("""
                insert into public.private_media(id,owner_id,command_id,request_hash,content_hash,name,format,length,width,height,phase)
                values($1,$2,$3,$4,$4,'draft-image.png',1,1024,64,64,1)
                """, mediaId, admin.Id, Guid.NewGuid(), hash);
            await fixture.Exec("insert into public.article_revision_media(article_id,revision,asset_id) values($1,$2,$3)", draftId, schedule.Revision, mediaId);
            await fixture.Exec("insert into public.article_revision_cover(article_id,revision,asset_id) values($1,$2,$3)", draftId, schedule.Revision, mediaId);
            await fixture.Exec("insert into public.author_recent_open_collection(site_id,owner_id,revision) values($1,$2,1) on conflict do nothing", siteId, admin.Id);
            await fixture.Exec("insert into public.author_recent_open(site_id,owner_id,article_id,article_revision,sequence,opened_at) values($1,$2,$3,$4,1,now())",
                siteId, admin.Id, draftId, schedule.Revision);
            await fixture.Exec("""
                insert into public.author_text_document(owner_id,article_id,revision,profile,title_digest,body_digest,summary_digest)
                values($1,$2,$3,3,$4,$4,$4)
                """, admin.Id, draftId, schedule.Revision, hash);
            await fixture.Exec("""
                insert into public.author_text_posting(owner_id,article_id,field,ordinal,term,start_u16,end_u16,start_u8,end_u8,segment)
                values($1,$2,1,0,$3,0,4,0,4,0)
                """, admin.Id, draftId, hash);

            // Soft delete draft into trash.
            Aeds.Decode(await PostAuthor(client, WireRoutes.Delete,
                Wire.EncodeArticleCommand(new(draftId, schedule.Revision, Guid.NewGuid(), "", "")), admin.Token, ct), FrameType.EmptySuccess);
            deletedRevision = schedule.Revision + 1;

            // Availability and preview over real HTTP.
            await SiteAedsFixture.AdminStatus(client, HttpMethod.Get, WireRoutes.AdminArticleTrashPurgeAvailability, reader.Token, ct, Unauthorized);
            await SiteAedsFixture.AdminStatus(client, HttpMethod.Get, WireRoutes.AdminArticleTrashPurgeAvailability, admin.Token, ct, NoContent);
            var previewBytes = await SiteAedsFixture.AdminBytes(client, HttpMethod.Get,
                $"{WireRoutes.AdminArticleTrashPurgePreview}?articleId={draftId}&revision={deletedRevision}", admin.Token, ct);
            var preview = Wire.DecodeAdminArticleTrashPurgePreview(previewBytes);
            Assert.Equal((draftId, deletedRevision, ArticleTrashPurgeDisposition.HardDelete, 0, "Disposable draft v2"),
                (preview.ArticleId, preview.ExpectedRevision, preview.Disposition, preview.BlockingCanvasCount, preview.Title));
        }

        // Direct store & Canvas fail-closed blocking checks.
        var (purgeStore, _, _) = CreateStores(fixture);
        var canvasId = Guid.NewGuid();
        var nodeId = Guid.NewGuid();
        await fixture.Exec("""
            insert into public.authoring_canvas(id,owner_id,revision,title,viewport_x,viewport_y,viewport_zoom,deleted,touched_at)
            values($1,$2,1,'Blocking canvas',0,0,100,false,now())
            """, canvasId, admin.Id);
        await fixture.Exec("""
            insert into public.canvas_node(canvas_id,id,kind,x,y,width,height,article_id,pinned_revision,member_ids)
            values($1,$2,0,0,0,240,160,$3,$4,'{}'::uuid[])
            """, canvasId, nodeId, draftId, deletedRevision);

        var blockedPreview = await purgeStore.PreviewTrashPurge(admin.Token, draftId, deletedRevision, ct);
        Assert.Equal((ArticleTrashPurgeDisposition.HardDelete, 1), (blockedPreview.Disposition, blockedPreview.BlockingCanvasCount));

        var intent = new AdminArticleTrashPurgeIntent(draftId, deletedRevision, ArticleTrashPurgeDisposition.HardDelete, Guid.NewGuid());
        var fingerprint = SHA256.HashData(Wire.EncodeAdminArticleTrashPurgeIntent(intent));
        await Denied(Rejection.Conflict, () => purgeStore.BeginTrashPurgeStepUp(admin.Token, intent, ct));
        var blockedProof = await SeedTrashProof(fixture, admin, fingerprint);
        await Denied(Rejection.Conflict, () => purgeStore.ExecuteTrashPurge(admin.Token, blockedProof, intent, ct));
        Assert.Equal(1L, await fixture.Scalar<long>("select count(*) from public.article where id=$1", draftId));

        // Remove Canvas reference and verify wrong disposition and wrong proof still fail closed.
        await fixture.Exec("delete from public.canvas_node where canvas_id=$1 and id=$2", canvasId, nodeId);
        var wrongDisposition = intent with { Disposition = ArticleTrashPurgeDisposition.SealLedgerRetained };
        await Denied(Rejection.Conflict, () => purgeStore.BeginTrashPurgeStepUp(admin.Token, wrongDisposition, ct));
        await Denied(Rejection.Forbidden, () => purgeStore.ExecuteTrashPurge(admin.Token, null, intent, ct));
        var validProof = await SeedTrashProof(fixture, admin, fingerprint);
        await Denied(Rejection.Forbidden, () => purgeStore.ExecuteTrashPurge(otherAdmin.Token, validProof, intent, ct));

        // Execute physical hard delete and verify idempotent replay + conflicting command key rejection.
        var receipt = await purgeStore.ExecuteTrashPurge(admin.Token, validProof, intent, ct);
        Assert.Equal(new AdminArticleTrashPurgeReceipt(draftId, deletedRevision, ArticleTrashPurgeDisposition.HardDelete), receipt);
        Assert.Equal(receipt, await purgeStore.ExecuteTrashPurge(admin.Token, null, intent, ct));
        await Denied(Rejection.Conflict, () => purgeStore.ExecuteTrashPurge(admin.Token, null, intent with { ExpectedRevision = deletedRevision + 1 }, ct));

        // Verify article and every dependent row are physically removed while private_media asset stays intact.
        foreach (var table in new[]
        {
            "article", "article_revision", "article_command", "article_publication_history", "blog_outbox", "article_revision_category",
            "article_revision_tag", "article_revision_media", "article_revision_cover", "article_schedule",
            "property_article", "property_value", "article_property_snapshot", "article_revision_property_snapshot",
            "author_recent_open", "author_text_document", "author_text_posting",
        })
        {
            var idCol = table == "article" ? "id" : "article_id";
            Assert.Equal(0L, await fixture.Scalar<long>($"select count(*) from public.{table} where {idCol}=$1", draftId));
        }
        Assert.Equal(1L, await fixture.Scalar<long>("select count(*) from public.private_media where id=$1", mediaId));
        Assert.Equal(1L, await fixture.Scalar<long>(
            "select count(*) from public.admin_article_trash_purge where principal_id=$1 and command_id=$2 and article_id=$3 and disposition=1",
            admin.Id, intent.IdempotencyKey, draftId));

        var verify = await FixtureProcess.Run(FixtureProcess.Cli(fixture.ConnectionString, null, "verify"), ct);
        Assert.True(verify.Code == 0, $"CLI verify failed after hard delete:\n{verify.Output}\n{verify.Error}");
    }

    [PostgresFact]
    public async Task SealLedgerRetainedHidesPublishedArticleEverywhereAndKeepsCanonicalVerifyGreen()
    {
        await using var fixture = await ScratchDatabase.CreateTimed(out var ct, TimeSpan.FromSeconds(45));
        var admin = await fixture.AdminAsync("trash-seal-admin", minutes: 5, ct: ct);

        int articleId;
        long deletedRevision;
        var settings = new Dictionary<string, string>
        {
            ["FSUSBLOG_PUBLIC_ORIGIN"] = "https://blog.example.test",
            ["FSUSBLOG_PASSKEY_ORIGIN"] = ServerProcess.DefaultAdminOrigin,
        };

        await using (var server = await ServerProcess.Start(fixture.ConnectionString, ct, settings))
        {
            var client = server.Client;
            var draft = Wire.DecodeDraft(await PostAuthor(client, WireRoutes.Save,
                Wire.EncodeArticleCommand(new(0, 0, Guid.NewGuid(), "Published immutable article", "Published body retained in canonical ledger.")), admin.Token, ct));
            articleId = draft.Id;
            var published = Wire.DecodeDraft(await PostAuthor(client, WireRoutes.Publish,
                Wire.EncodeArticleCommand(new(articleId, draft.Revision, Guid.NewGuid(), "", "")), admin.Token, ct));

            var siteId = await fixture.Scalar<Guid>("select site_id from public.authoring_recovery_site");
            await fixture.Exec("insert into public.author_recent_open_collection(site_id,owner_id,revision) values($1,$2,1) on conflict do nothing", siteId, admin.Id);
            await fixture.Exec("insert into public.author_recent_open(site_id,owner_id,article_id,article_revision,sequence,opened_at) values($1,$2,$3,$4,1,now())",
                siteId, admin.Id, articleId, published.Revision);

            // Soft delete the published article into trash.
            Aeds.Decode(await PostAuthor(client, WireRoutes.Delete,
                Wire.EncodeArticleCommand(new(articleId, published.Revision, Guid.NewGuid(), "", "")), admin.Token, ct), FrameType.EmptySuccess);
            deletedRevision = published.Revision + 1;

            // Preview over HTTP must classify as SealLedgerRetained.
            var preview = Wire.DecodeAdminArticleTrashPurgePreview(await SiteAedsFixture.AdminBytes(client, HttpMethod.Get,
                $"{WireRoutes.AdminArticleTrashPurgePreview}?articleId={articleId}&revision={deletedRevision}", admin.Token, ct));
            Assert.Equal((articleId, deletedRevision, ArticleTrashPurgeDisposition.SealLedgerRetained, 0, "Published immutable article"),
                (preview.ArticleId, preview.ExpectedRevision, preview.Disposition, preview.BlockingCanvasCount, preview.Title));
        }

        var (purgeStore, restoreStore, publicationStore) = CreateStores(fixture);
        var wrongIntent = new AdminArticleTrashPurgeIntent(articleId, deletedRevision, ArticleTrashPurgeDisposition.HardDelete, Guid.NewGuid());
        await Denied(Rejection.Conflict, () => purgeStore.BeginTrashPurgeStepUp(admin.Token, wrongIntent, ct));

        var intent = new AdminArticleTrashPurgeIntent(articleId, deletedRevision, ArticleTrashPurgeDisposition.SealLedgerRetained, Guid.NewGuid());
        var fingerprint = SHA256.HashData(Wire.EncodeAdminArticleTrashPurgeIntent(intent));
        var proof = await SeedTrashProof(fixture, admin, fingerprint);

        var receipt = await purgeStore.ExecuteTrashPurge(admin.Token, proof, intent, ct);
        Assert.Equal(new AdminArticleTrashPurgeReceipt(articleId, deletedRevision, ArticleTrashPurgeDisposition.SealLedgerRetained), receipt);
        Assert.Equal(receipt, await purgeStore.ExecuteTrashPurge(admin.Token, null, intent, ct));

        // Verify article is sealed while canonical publication ledger and revisions stay intact.
        Assert.Equal(1L, await fixture.Scalar<long>("select count(*) from public.article where id=$1 and deleted and purged_at is not null", articleId));
        Assert.Equal(0L, await fixture.Scalar<long>("select count(*) from public.author_recent_open where article_id=$1", articleId));
        Assert.True(await fixture.Scalar<long>("select count(*) from public.article_publication_canonical where article_id=$1", articleId) >= 1);
        Assert.True(await fixture.Scalar<long>("select count(*) from public.article_publication_history where article_id=$1", articleId) >= 2);
        Assert.Equal(1L, await fixture.Scalar<long>(
            "select count(*) from public.admin_article_trash_purge where principal_id=$1 and command_id=$2 and article_id=$3 and disposition=2",
            admin.Id, intent.IdempotencyKey, articleId));

        // Verify fail-closed lockdown across trash preview, restore, republish, inventories, and author restore endpoint.
        await Denied(Rejection.Conflict, () => purgeStore.PreviewTrashPurge(admin.Token, articleId, deletedRevision, ct));
        await Denied(Rejection.Conflict, () => restoreStore.BeginTrashRestoreStepUp(admin.Token, new(articleId, deletedRevision, Guid.NewGuid()), ct));
        await Denied(Rejection.Conflict, () => publicationStore.PreviewTrashPublication(admin.Token, articleId, deletedRevision, ct));

        await using (var server = await ServerProcess.Start(fixture.ConnectionString, ct, settings))
        {
            var client = server.Client;
            var adminTrash = await SiteAedsFixture.AdminBytes(client, HttpMethod.Get,
                $"{WireRoutes.AdminArticleInventory}?trash=1", admin.Token, ct);
            Assert.Equal(0, BinaryPrimitives.ReadInt32LittleEndian(Aeds.Decode(adminTrash, FrameType.AuthorArticlePage)));
            var adminActive = await SiteAedsFixture.AdminBytes(client, HttpMethod.Get,
                WireRoutes.AdminArticleInventory, admin.Token, ct);
            Assert.Equal(0, BinaryPrimitives.ReadInt32LittleEndian(Aeds.Decode(adminActive, FrameType.AuthorArticlePage)));
            using (var authorTrash = Ok(await SiteAedsFixture.Send(client, HttpMethod.Get, $"{WireRoutes.AuthorArticles}?trash=1", null, admin.Token, null, ct)))
                Assert.Equal(0, BinaryPrimitives.ReadInt32LittleEndian(Aeds.Decode(await authorTrash.Content.ReadAsByteArrayAsync(ct), FrameType.AuthorArticlePage)));
            using (var authorRestore = await SiteAedsFixture.Send(client, HttpMethod.Post, WireRoutes.Restore,
                Wire.EncodeArticleCommand(new(articleId, deletedRevision, Guid.NewGuid(), "", "")), admin.Token, null, ct))
                Assert.Equal(NotFound, authorRestore.StatusCode);
        }

        // Verify CLI schema/publication/purge checks AND canonical digest verification pass 100%.
        var verify = await FixtureProcess.Run(FixtureProcess.Cli(fixture.ConnectionString, null, "verify"), ct);
        Assert.True(verify.Code == 0, $"CLI verify failed after seal:\n{verify.Output}\n{verify.Error}");
        var canonicalVerify = await FixtureProcess.Run(FixtureProcess.Cli(fixture.ConnectionString, null, "publication-canonical", "verify"), ct);
        Assert.True(canonicalVerify.Code == 0, $"CLI publication-canonical verify failed after seal:\n{canonicalVerify.Output}\n{canonicalVerify.Error}");
        Assert.Contains("\"verifiedPublications\":1", canonicalVerify.Output);
    }

    private static (AdminArticleTrashPurgeStore Purge, AdminArticleTrashRestoreStore Restore, AdminArticleTrashPublicationStore Publication)
        CreateStores(ScratchDatabase fixture)
    {
        var gate = new AdminSessionGate(fixture.DataSource, null);
        var passkeys = new PasskeyStore(fixture.DataSource, new PasskeyConfiguration(new Uri("https://localhost"), "localhost"));
        var stepUp = new AdminStepUpService(gate, passkeys);
        return (new(gate, stepUp), new(gate, stepUp), new(gate, stepUp));
    }

    private static async Task<string> SeedTrashProof(ScratchDatabase fixture, (Guid Id, string Token, byte[] Digest) actor, byte[] fingerprint) =>
        (await fixture.SeedStepUpProof("admin_article_trash_step_up", actor.Id, actor.Digest, (int)AdminStepUpAction.PurgeArticleTrash, fingerprint)).Token;

    private static async Task<byte[]> PostAuthor(HttpClient client, string path, byte[] frame, string token, CancellationToken ct)
    {
        using var response = Ok(await SiteAedsFixture.Send(client, HttpMethod.Post, path, frame, token, null, ct));
        return await response.Content.ReadAsByteArrayAsync(ct);
    }

    private static async Task Denied(Rejection expected, Func<Task> action)
    {
        var error = await Assert.ThrowsAsync<BusinessException>(action);
        Assert.Equal(expected, error.Rejection);
    }
}
