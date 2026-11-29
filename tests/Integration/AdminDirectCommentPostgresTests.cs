namespace FsusBlog.V2.Integration.Tests;

public sealed class AdminDirectCommentPostgresTests
{
    [PostgresFact]
    public async Task AdminPublishesDirectCommentsRepliesWithOfficialBadgesAndEditsWithoutReModeration()
    {
        await using var fixture = await ScratchDatabase.CreateTimed(out var ct);
        var owner = await fixture.SignInAdmin("article-owner", ct, minutes: 10);
        var coAdmin = await fixture.SignInAdmin("site-co-admin", ct, minutes: 10);
        var reader = await fixture.SignInSiteUser("public-reader", ct, minutes: 10);

        var ownerName = await fixture.Scalar<string>("select name from public.blog_user where id=$1", owner.Id);
        await fixture.Exec("insert into public.comment_public_handle(user_id,display_name) values($1,$2),($3,$4)",
            coAdmin.Id, "编辑小助手", reader.Id, "热心读者");

        await using var server = await ServerProcess.Start(fixture.ConnectionString, ct);
        var openDraft = await SiteAedsFixture.SaveAndPublish(server.Client, owner.Token, "Open comment article", "Body text", ct);
        var closedDraft = await SiteAedsFixture.SaveAndPublish(server.Client, owner.Token, "Closed comment article", "Body text", ct);
        var openPub = await fixture.Scalar<long>("select publication_id from public.article_publication where article_id=$1", openDraft.Id);
        var closedPub = await fixture.Scalar<long>("select publication_id from public.article_publication where article_id=$1", closedDraft.Id);
        await fixture.Exec("insert into public.comment_public_write(article_id) values($1)", openDraft.Id);

        // 1. Closed-comment article still rejects admin fail-closed (403).
        await CheckStatusAsync(Forbidden, Send(WireRoutes.PublicCommentEligibility.Replace("{articleId:int}", closedDraft.Id.ToString()) + $"?publication={closedPub}",
            HttpMethod.Get, owner.Token));

        // 2. Owner admin without comment_public_handle falls back to blog_user.name and receives X-Fsus-Comment-Pow-Exempt: 1.
        using (var resp = Ok(await Send(EligibilityRoute(openDraft.Id, openPub), HttpMethod.Get, owner.Token)))
        {
            Assert.Equal("1", Assert.Single(resp.Headers.GetValues(WireHeaders.PublicCommentPowExempt)));
            var elig = Wire.DecodePublicCommentEligibility(await resp.Content.ReadAsByteArrayAsync(ct));
            Assert.Equal(ownerName, elig.DisplayName);
        }

        // 3. Co-admin with comment_public_handle uses custom display_name and receives X-Fsus-Comment-Pow-Exempt: 1.
        using (var resp = Ok(await Send(EligibilityRoute(openDraft.Id, openPub), HttpMethod.Get, coAdmin.Token)))
        {
            Assert.Equal("1", Assert.Single(resp.Headers.GetValues(WireHeaders.PublicCommentPowExempt)));
            var elig = Wire.DecodePublicCommentEligibility(await resp.Content.ReadAsByteArrayAsync(ct));
            Assert.Equal("编辑小助手", elig.DisplayName);
        }

        // 4. Reader does NOT receive X-Fsus-Comment-Pow-Exempt and cannot bypass PoW.
        using (var resp = Ok(await Send(EligibilityRoute(openDraft.Id, openPub), HttpMethod.Get, reader.Token)))
        {
            Assert.False(resp.Headers.Contains(WireHeaders.PublicCommentPowExempt));
            Assert.Equal("热心读者", Wire.DecodePublicCommentEligibility(await resp.Content.ReadAsByteArrayAsync(ct)).DisplayName);
        }
        var readerNoPowKey = Guid.NewGuid();
        var readerNoPowFrame = Wire.EncodePublicCommentSubmission(new(openDraft.Id, openPub, readerNoPowKey, true, "热心读者", "Reader without PoW"));
        await CheckStatusAsync(Unauthorized, Send(WireRoutes.SubmitPublicComment, HttpMethod.Post, reader.Token, readerNoPowFrame,
            configure: r => r.Headers.Add(WireHeaders.ClientMutationId, readerNoPowKey.ToString("D"))));

        // 5. Owner admin submits root comment directly WITHOUT PoW -> published immediately (status = 1, badge = "author").
        var ownerKey = Guid.NewGuid();
        var ownerFrame = Wire.EncodePublicCommentSubmission(new(openDraft.Id, openPub, ownerKey, true, ownerName, "作者直发评论"));
        var ownerResult = Wire.DecodePublicCommentSubmissionResult(await OkBytes(
            Send(WireRoutes.SubmitPublicComment, HttpMethod.Post, owner.Token, ownerFrame,
                configure: r => r.Headers.Add(WireHeaders.ClientMutationId, ownerKey.ToString("D"))), ct));
        Assert.Equal((openDraft.Id, (short)1, false), (ownerResult.ArticleId, ownerResult.ModerationStatus, ownerResult.Replayed));
        Assert.Equal("author", await fixture.Scalar<string>("select author_badge from public.comment where article_id=$1 and id=$2", openDraft.Id, ownerResult.CommentId));

        // 6. Co-admin submits root comment directly WITHOUT PoW -> published immediately (status = 1, badge = "admin").
        var coAdminKey = Guid.NewGuid();
        var coAdminFrame = Wire.EncodePublicCommentSubmission(new(openDraft.Id, openPub, coAdminKey, true, "编辑小助手", "管理员直发评论"));
        var coAdminResult = Wire.DecodePublicCommentSubmissionResult(await OkBytes(
            Send(WireRoutes.SubmitPublicComment, HttpMethod.Post, coAdmin.Token, coAdminFrame,
                configure: r => r.Headers.Add(WireHeaders.ClientMutationId, coAdminKey.ToString("D"))), ct));
        Assert.Equal((short)1, coAdminResult.ModerationStatus);
        Assert.Equal("admin", await fixture.Scalar<string>("select author_badge from public.comment where article_id=$1 and id=$2", openDraft.Id, coAdminResult.CommentId));

        // 7. Reader submits WITH valid PoW -> pending moderation (status = 0, author_badge IS NULL).
        var readerKey = Guid.NewGuid();
        var readerFrame = Wire.EncodePublicCommentSubmission(new(openDraft.Id, openPub, readerKey, true, "热心读者", "读者普通评论"));
        var readerNonce = Convert.ToHexStringLower(RandomNumberGenerator.GetBytes(16));
        var readerChallenge = await OkBytes(Send(WireRoutes.PublicCommentPowChallenge, HttpMethod.Post, reader.Token, readerFrame,
            configure: r =>
            {
                r.Headers.Add(WireHeaders.ClientMutationId, readerKey.ToString("D"));
                r.Headers.Add(WireHeaders.PowClientNonce, readerNonce);
            }), ct);
        var readerProof = PowFixture.SolveFrame(readerChallenge, readerNonce, ct);
        var readerResult = Wire.DecodePublicCommentSubmissionResult(await OkBytes(
            Send(WireRoutes.SubmitPublicComment, HttpMethod.Post, reader.Token, readerFrame,
                configure: r =>
                {
                    r.Headers.Add(WireHeaders.ClientMutationId, readerKey.ToString("D"));
                    r.Headers.Add(WireHeaders.PowProof, readerProof);
                }), ct));
        Assert.Equal((short)0, readerResult.ModerationStatus);
        Assert.True(await fixture.Scalar<bool>("select author_badge is null from public.comment where article_id=$1 and id=$2", openDraft.Id, readerResult.CommentId));

        // 8. Approve reader's comment, then owner admin replies directly WITHOUT PoW -> published immediately + inbox notice delivered to reader!
        await fixture.Exec("update public.comment set moderation_status=1,moderation_version=2 where article_id=$1 and id=$2", openDraft.Id, readerResult.CommentId);
        var replyKey = Guid.NewGuid();
        var replyFrame = Wire.EncodePublicCommentReply(new(openDraft.Id, openPub, readerResult.CommentId, ownerName, "作者直接回复读者", replyKey, true));
        var replyResult = Wire.DecodePublicCommentSubmissionResult(await OkBytes(
            Send(WireRoutes.SubmitPublicCommentReply, HttpMethod.Post, owner.Token, replyFrame, owner.Handle,
                configure: r => r.Headers.Add(WireHeaders.ClientMutationId, replyKey.ToString("D"))), ct));
        Assert.Equal((short)1, replyResult.ModerationStatus);
        Assert.Equal("author", await fixture.Scalar<string>("select author_badge from public.comment where article_id=$1 and id=$2", openDraft.Id, replyResult.CommentId));
        Assert.Equal(1L, await fixture.Scalar<long>(
            "select count(*) from public.comment_reply_notice where article_id=$1 and reply_id=$2 and recipient_id=$3",
            openDraft.Id, replyResult.CommentId, reader.Id));

        // 9. Public comment read wire frame carries exact official badges ("author", "admin", "")!
        var rootBytes = await OkBytes(server.Client.GetAsync(WireRoutes.CommentRoots.Replace("{articleId:int}", openDraft.Id.ToString()), ct), ct);
        var decodedRoots = ReadBadgesFromRootCursor(rootBytes);
        Assert.Equal("author", decodedRoots[ownerResult.CommentId]);
        Assert.Equal("admin", decodedRoots[coAdminResult.CommentId]);
        Assert.Equal("", decodedRoots[readerResult.CommentId]);
        Assert.Equal("author", decodedRoots[replyResult.CommentId]);

        // 10. Owner admin edits own comment -> stays moderation_status=1 (public!) with audit snapshot.
        var editChallengeRequest = Aeds.Encode(FrameType.CommentManagementChallengeRequest, """{"purpose":"edit","capabilitySecret":null}"""u8);
        var editChallengeBytes = await OkBytes(Send(
            WireRoutes.CommentAuthorChallenge.Replace("{id:long}", ownerResult.CommentId.ToString()),
            HttpMethod.Post, owner.Token, editChallengeRequest, owner.Handle), ct);
        var editChallenge = DecodeChallenge(editChallengeBytes);
        var editFrame = Aeds.Encode(FrameType.CommentAuthorEditRequest,
            JsonSerializer.SerializeToUtf8Bytes(new { expectedVersion = editChallenge.Version, content = "作者编辑后的公开评论", challenge = editChallenge.Token }));
        var editResultBytes = await OkBytes(Send(
            WireRoutes.CommentAuthorEdit.Replace("{id:long}", ownerResult.CommentId.ToString()),
            HttpMethod.Post, owner.Token, editFrame, owner.Handle), ct);
        Assert.Equal((short)1, await fixture.Scalar<short>("select moderation_status from public.comment where article_id=$1 and id=$2", openDraft.Id, ownerResult.CommentId));
        Assert.Equal("作者编辑后的公开评论", await fixture.Scalar<string>("select body from public.comment where article_id=$1 and id=$2", openDraft.Id, ownerResult.CommentId));
        Assert.Equal(1L, await fixture.Scalar<long>(
            "select count(*) from public.comment_author_edited where article_id=$1 and comment_id=$2 and moderation_status=1",
            openDraft.Id, ownerResult.CommentId));
        Assert.Equal((short)1, ReadMutationStatus(editResultBytes));

        // 11. Reader editing own published comment STILL returns to moderation_status=0 (fail-closed).
        var readerEditChallengeBytes = await OkBytes(Send(
            WireRoutes.CommentAuthorChallenge.Replace("{id:long}", readerResult.CommentId.ToString()),
            HttpMethod.Post, reader.Token, editChallengeRequest, reader.Handle), ct);
        var readerEditChallenge = DecodeChallenge(readerEditChallengeBytes);
        var readerEditFrame = Aeds.Encode(FrameType.CommentAuthorEditRequest,
            JsonSerializer.SerializeToUtf8Bytes(new { expectedVersion = readerEditChallenge.Version, content = "读者编辑后需重审", challenge = readerEditChallenge.Token }));
        var readerEditResultBytes = await OkBytes(Send(
            WireRoutes.CommentAuthorEdit.Replace("{id:long}", readerResult.CommentId.ToString()),
            HttpMethod.Post, reader.Token, readerEditFrame, reader.Handle), ct);
        Assert.Equal((short)0, await fixture.Scalar<short>("select moderation_status from public.comment where article_id=$1 and id=$2", openDraft.Id, readerResult.CommentId));
        Assert.Equal((short)0, ReadMutationStatus(readerEditResultBytes));

        static string EligibilityRoute(int articleId, long pub) =>
            $"{WireRoutes.PublicCommentEligibility.Replace("{articleId:int}", articleId.ToString())}?publication={pub}";

        Task<HttpResponseMessage> Send(string route, HttpMethod method, string token, byte[]? frame = null,
            string? handle = null, Action<HttpRequestMessage>? configure = null)
        {
            var req = SiteAedsFixture.Request(method, route, frame, token, handle);
            req.Headers.Host = ServerProcess.DefaultAdminHost;
            if (method == HttpMethod.Post) req.Headers.Add("Origin", ServerProcess.DefaultAdminOrigin);
            configure?.Invoke(req);
            return server.Client.SendAsync(req, ct);
        }
    }

    private static (string Token, long Version) DecodeChallenge(byte[] frame)
    {
        using var doc = JsonDocument.Parse(Aeds.Decode(frame, FrameType.CommentManagementChallengeResponse).ToArray());
        return (doc.RootElement.GetProperty("challenge").GetString()!, doc.RootElement.GetProperty("currentVersion").GetInt64());
    }

    private static short ReadMutationStatus(byte[] frame)
    {
        using var doc = JsonDocument.Parse(Aeds.Decode(frame, FrameType.CommentAuthorMutationResult).ToArray());
        return (short)doc.RootElement.GetProperty("moderationStatus").GetInt32();
    }

    private static Dictionary<long, string> ReadBadgesFromRootCursor(byte[] frame)
    {
        var payload = Aeds.Decode(frame, FrameType.CommentTreeRootCursor);
        var pos = 0;
        pos += 8; // next
        pos += 1; // hasMore
        var count = BinaryPrimitives.ReadInt32LittleEndian(payload.Slice(pos, 4)); pos += 4;
        var badges = new Dictionary<long, string>();
        for (var i = 0; i < count; i++)
        {
            ReadNode(payload, ref pos, badges);
            var childCount = BinaryPrimitives.ReadInt32LittleEndian(payload.Slice(pos, 4)); pos += 4;
            for (var c = 0; c < childCount; c++) ReadNode(payload, ref pos, badges);
        }
        return badges;

        static void ReadNode(ReadOnlySpan<byte> data, ref int offset, Dictionary<long, string> output)
        {
            var id = BinaryPrimitives.ReadInt64LittleEndian(data.Slice(offset, 8));
            offset += 8 * 4; // id, parentId, rootId, replyToId
            offset += 4 * 2; // depth, childCount
            offset += 4; // 4 bool/byte flags
            offset += 8; // createdAt
            offset += 4; // reserved
            var contentLen = BinaryPrimitives.ReadInt32LittleEndian(data.Slice(offset, 4)); offset += 4;
            offset += 4; // totalBytes
            offset += contentLen;
            var authorLen = BinaryPrimitives.ReadInt32LittleEndian(data.Slice(offset, 4)); offset += 4;
            output[id] = ReadAuthorBadge(data.Slice(offset, authorLen));
            offset += authorLen;
            var replyLen = BinaryPrimitives.ReadInt32LittleEndian(data.Slice(offset, 4)); offset += 4;
            offset += replyLen;
        }

        static string ReadAuthorBadge(ReadOnlySpan<byte> author)
        {
            // Layout: 4 bytes header, then 4 pairs of (offset, length) for [displayName, displayLanguage, badge, scopeLabel]
            var badgeOffset = BinaryPrimitives.ReadInt32LittleEndian(author.Slice(4 + 2 * 8, 4));
            var badgeLen = BinaryPrimitives.ReadInt32LittleEndian(author.Slice(4 + 2 * 8 + 4, 4));
            return Encoding.UTF8.GetString(author.Slice(36 + badgeOffset, badgeLen));
        }
    }
}
