using System.Security.Cryptography;

namespace FsusBlog.V2.Server.Administration;

internal sealed class AdminArticleTrashPurgeStore(AdminSessionGate gate, AdminStepUpService stepUp)
{
    private const string RetainedLedgerPredicate = """
        a.publication_count > 0
        or exists(select from public.article_publication p where p.article_id = a.id)
        or exists(select from public.article_publication_history h where h.article_id = a.id
            and (h.publication_id is not null or h.publication_no > 0 or h.kind <> 'delete' or h.admin_actor_id is not null))
        or exists(select from public.article_publication_rights pr where pr.article_id = a.id)
        or exists(select from public.article_publication_responsibility ps where ps.article_id = a.id)
        or exists(select from public.article_publication_canonical pc where pc.article_id = a.id)
        or exists(select from public.article_publication_media pm where pm.article_id = a.id)
        or exists(select from public.admin_article_rollback rb where rb.article_id = a.id)
        or exists(select from public.comment c where c.article_id = a.id)
        or exists(select from public.comment_public_write cw where cw.article_id = a.id)
        or exists(select from public.article_read_hour rh where rh.article_id = a.id)
        or exists(select from public.article_read_dwell rd where rd.article_id = a.id)
        or exists(select from public.article_read_total rt where rt.article_id = a.id)
        """;

    private const string BlockingCanvasCountSql = """
        select count(distinct canvas_id)::integer from (
            select canvas_id from public.canvas_node where article_id = $1
            union
            select canvas_id from public.canvas_link_plan where applied_article_id = $1
        ) refs
        """;

    internal Task CheckTrashPurgeAvailability(string? session, CancellationToken ct) =>
        AdminArticleRollbackStore.CheckAvailability(gate, session, RequireTrashPurgeSchema, ct);

    internal Task<AdminArticleTrashPurgePreview> PreviewTrashPurge(string? session, int article, long revision, CancellationToken ct) =>
        gate.WithLiveAdmin(session, async (db, tx, _) =>
        {
            await RequireTrashPurgeSchema(db, tx, ct);
            return await ReadPreview(db, tx, article, revision, locking: false, ct);
        }, ct);

    internal Task<byte[]> BeginTrashPurgeStepUp(string? session, AdminArticleTrashPurgeIntent intent, CancellationToken ct) =>
        stepUp.BeginStepUp(session, TrashPurgeFingerprint(intent), async (db, tx, _) =>
        {
            await RequireTrashPurgeSchema(db, tx, ct);
            var preview = await ReadPreview(db, tx, intent.ArticleId, intent.ExpectedRevision, locking: false, ct);
            RequireActionableIntent(intent, preview);
        }, ct, AdminStepUpAction.PurgeArticleTrash);

    internal Task<byte[]> CompleteTrashPurgeStepUp(string? session, PasskeyLoginRequest request, CancellationToken ct) =>
        stepUp.CompleteStepUp(session, request, AdminStepUpAction.PurgeArticleTrash, ct, RequireTrashPurgeSchema);

    internal Task<AdminArticleTrashPurgeReceipt> ExecuteTrashPurge(string? session, string? proof, AdminArticleTrashPurgeIntent intent,
        CancellationToken ct) => gate.WithLiveAdmin(session, async (db, tx, admin) =>
    {
        await RequireTrashPurgeSchema(db, tx, ct);
        var fingerprint = TrashPurgeFingerprint(intent);
        await Store.LockCommand(db, tx, admin.Id, intent.IdempotencyKey, ct);
        if (await SqlCommands.QueryOne(db, tx, ct, """
            select fingerprint,article_id,expected_revision,disposition from public.admin_article_trash_purge
            where principal_id=$1 and command_id=$2
            """, previous => CryptographicOperations.FixedTimeEquals(fingerprint, previous.GetFieldValue<byte[]>(0))
                ? new AdminArticleTrashPurgeReceipt(previous.GetInt32(1), previous.GetInt64(2),
                    (ArticleTrashPurgeDisposition)previous.GetInt16(3))
                : throw new BusinessException(Rejection.Conflict, "This administrator command key is already in use."),
            admin.Id, intent.IdempotencyKey) is { } replayed)
            return replayed;

        await stepUp.RequireProofAsync(db, tx, admin, proof, fingerprint, ct, AdminStepUpAction.PurgeArticleTrash,
            "A current Passkey proof for this exact trash permanent deletion is required.");

        var preview = await ReadPreview(db, tx, intent.ArticleId, intent.ExpectedRevision, locking: true, ct);
        RequireActionableIntent(intent, preview);

        if (preview.Disposition == ArticleTrashPurgeDisposition.HardDelete)
            await HardDeleteDraftAsync(db, tx, intent.ArticleId, ct);
        else
            await SealPublishedArticleAsync(db, tx, intent.ArticleId, intent.ExpectedRevision, ct);

        await SqlCommands.Execute(db, tx, ct, """
            insert into public.admin_article_trash_purge(principal_id,command_id,fingerprint,article_id,expected_revision,disposition)
            values($1,$2,$3,$4,$5,$6)
            """, admin.Id, intent.IdempotencyKey, fingerprint, intent.ArticleId, intent.ExpectedRevision, (short)preview.Disposition);

        return new AdminArticleTrashPurgeReceipt(intent.ArticleId, intent.ExpectedRevision, preview.Disposition);
    }, ct);

    private static async Task<AdminArticleTrashPurgePreview> ReadPreview(NpgsqlConnection db, NpgsqlTransaction tx,
        int article, long expectedRevision, bool locking, CancellationToken ct)
    {
        if (locking && await SqlCommands.Scalar(db, tx, ct, "select id from public.article where id=$1 for update", article) is null)
            throw AdminArticleTrashRestoreStore.TrashRestoreConflict();

        var (revision, title, retainedLedger) = await SqlCommands.QueryRequired(db, tx, ct, $"""
            select a.revision, a.title, ({RetainedLedgerPredicate})
            from public.article a
            where {AdminArticleTrashRestoreStore.TrashArticlePredicate}
            """, row => (row.GetInt64(0), row.GetString(1), row.GetBoolean(2)),
            AdminArticleTrashRestoreStore.TrashRestoreConflict, article);

        if (revision != expectedRevision) throw AdminArticleTrashRestoreStore.TrashRestoreConflict();

        var blockingCanvasCount = (int)(await SqlCommands.Scalar(db, tx, ct, BlockingCanvasCountSql, article))!;
        var disposition = retainedLedger
            ? ArticleTrashPurgeDisposition.SealLedgerRetained
            : ArticleTrashPurgeDisposition.HardDelete;
        return new AdminArticleTrashPurgePreview(article, revision, disposition, blockingCanvasCount, title);
    }

    private static void RequireActionableIntent(AdminArticleTrashPurgeIntent intent, AdminArticleTrashPurgePreview preview)
    {
        if (preview.Disposition != intent.Disposition)
            throw new BusinessException(Rejection.Conflict, "The article trash purge disposition changed. Reload the trash.");
        if (preview.BlockingCanvasCount > 0)
            throw new BusinessException(Rejection.Conflict,
                $"This article is still referenced by {preview.BlockingCanvasCount} Canvas document(s). Remove those Canvas references before permanently deleting it.");
    }

    private static async Task HardDeleteDraftAsync(NpgsqlConnection db, NpgsqlTransaction tx, int articleId, CancellationToken ct)
    {
        if (await SqlCommands.Scalar(db, tx, ct, "select to_regclass('public.article_revision_media_import') is not null") is true)
            await SqlCommands.Execute(db, tx, ct, "delete from public.article_revision_media_import where article_id=$1", articleId);

        string[] statements =
        [
            "delete from public.article_revision_cover where article_id=$1",
            "delete from public.article_revision_media where article_id=$1",
            "delete from public.author_document_export where article_id=$1",
            "delete from public.author_text_posting where article_id=$1",
            "delete from public.author_text_document where article_id=$1",
            "delete from public.author_text_property_posting where article_id=$1",
            "delete from public.author_text_property_document where article_id=$1",
            "delete from public.article_revision_property_snapshot where article_id=$1",
            "delete from public.article_property_snapshot_field where article_id=$1",
            "delete from public.article_property_snapshot where article_id=$1",
            "delete from public.property_value_command where article_id=$1",
            "delete from public.property_value where article_id=$1",
            "delete from public.property_article where article_id=$1",
            "delete from public.author_recent_open where article_id=$1",
            "delete from public.article_schedule where article_id=$1",
            "delete from public.article_schedule_receipt r using public.article_command c where r.actor_id=c.actor_id and r.command_id=c.command_id and c.article_id=$1",
            "delete from public.article_rollback where article_id=$1",
            "delete from public.admin_article_trash_restore where article_id=$1",
            "delete from public.article_body_insertion where article_id=$1",
            "delete from public.article_revision_tag where article_id=$1",
            "delete from public.article_revision_category where article_id=$1",
            "update public.article_revision_responsibility set source_snapshot_id=null where article_id=$1 and source_snapshot_id is not null",
            "delete from public.article_revision_responsibility where article_id=$1",
            "delete from public.article_revision_rights where article_id=$1",
            "delete from public.article_publication_history where article_id=$1",
            "delete from public.blog_outbox where article_id=$1",
            "delete from public.article_command where article_id=$1",
            // Delete revisions before article: article.(id,revision) FK is DEFERRABLE INITIALLY DEFERRED,
            // while article_revision.article_id -> article.id is immediate.
            "delete from public.article_revision where article_id=$1",
        ];

        foreach (var sql in statements)
            await SqlCommands.Execute(db, tx, ct, sql, articleId);

        if (await SqlCommands.Execute(db, tx, ct, "delete from public.article where id=$1", articleId) != 1)
            throw AdminArticleTrashRestoreStore.TrashRestoreConflict();
    }

    private static async Task SealPublishedArticleAsync(NpgsqlConnection db, NpgsqlTransaction tx, int articleId, long expectedRevision, CancellationToken ct)
    {
        string[] cleanupStatements =
        [
            "delete from public.author_recent_open where article_id=$1",
            "delete from public.author_text_posting where article_id=$1",
            "delete from public.author_text_document where article_id=$1",
            "delete from public.author_text_property_posting where article_id=$1",
            "delete from public.author_text_property_document where article_id=$1",
            "delete from public.article_schedule where article_id=$1",
        ];

        foreach (var sql in cleanupStatements)
            await SqlCommands.Execute(db, tx, ct, sql, articleId);

        if (await SqlCommands.Execute(db, tx, ct, """
            update public.article
            set purged_at = clock_timestamp()
            where id = $1 and deleted and purged_at is null and published_revision is null and revision = $2
            """, articleId, expectedRevision) != 1)
            throw AdminArticleTrashRestoreStore.TrashRestoreConflict();
    }

    private static Task RequireTrashPurgeSchema(NpgsqlConnection db, NpgsqlTransaction tx, CancellationToken ct) =>
        AdminArticleRollbackStore.RequireSchema(CurrentSchema.HasAdminArticleTrashPurgeAsync(db, tx, ct),
            "Administrator trash permanent deletion is unavailable.");

    private static byte[] TrashPurgeFingerprint(AdminArticleTrashPurgeIntent intent) =>
        SHA256.HashData(Wire.EncodeAdminArticleTrashPurgeIntent(intent));
}
