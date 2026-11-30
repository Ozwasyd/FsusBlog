namespace FsusBlog.V2.Integration.Tests;

public sealed class AdminSignInHistoryPostgresTests
{
    [PostgresFact]
    public async Task RecentSignInsUseOnlyTheCurrentAdminPrincipalAndDoNotSynthesizeUnlinkedSessions()
    {
        await using var fixture = await ScratchDatabase.CreateTimed(out var ct);
        var (gate, store) = OpenStore(fixture);
        var (owner, ownerCred) = await AddAdmin(fixture, "history-owner", ct);
        var (other, otherCred) = await AddAdmin(fixture, "history-other", ct);
        var (site, siteToken, _) = await fixture.SignInSiteUser("Site reader", ct, minutes: 10);
        Assert.Equal(site, await new Store(fixture.DataSource).WithSession(siteToken, false, (_, _, actor) => Task.FromResult(actor.Id), ct));
        await Denied(() => store.RecentSignIns(siteToken, ct));
        await Denied(() => store.RecentSignIns(null, ct));

        var preUpgrade = NewToken();
        await fixture.Exec("""
            insert into public.user_session(digest,user_id,generation,expires_at,passkey_credential_id)
            values($1,$2,1,clock_timestamp()+interval '10 minutes',$3)
            """, Digest(preUpgrade), owner, ownerCred);
        var unlinked = await store.RecentSignIns(preUpgrade, ct);
        Assert.Empty(unlinked.History.SignIns);
        Assert.Equal((await gate.SessionWithPermissionBinding(preUpgrade, ct)).PermissionSession, unlinked.PermissionSession);

        var ownerToken = await Record(fixture, owner, ownerCred, ct);
        var otherToken = await Record(fixture, other, otherCred, ct);
        var otherSecond = await Record(fixture, other, otherCred, ct);
        // Multi-device unified sessions: both sessions for 'other' remain active simultaneously.
        Assert.Equal(2, (await store.RecentSignIns(otherToken, ct)).History.SignIns.Count(row => row.State == AdminSignInState.Current));
        Assert.Equal(2, (await store.RecentSignIns(otherSecond, ct)).History.SignIns.Count(row => row.State == AdminSignInState.Current));
        var current = await store.RecentSignIns(ownerToken, ct);
        Assert.Equal((1L, AdminSignInState.Current), (current.History.Generation, Assert.Single(current.History.SignIns).State));
        Assert.Matches("^[a-f0-9]{64}$", current.PermissionSession);
        Assert.NotEqual(ownerToken, current.PermissionSession);
        Assert.NotEqual(unlinked.PermissionSession, current.PermissionSession);
        Assert.Equal((await gate.SessionWithPermissionBinding(ownerToken, ct)).PermissionSession, current.PermissionSession);
        var packet = Wire.EncodeAdminSignInHistorySnapshot(current.History);
        var roundtrip = Wire.DecodeAdminSignInHistorySnapshot(packet);
        Assert.Equal(current.History.Generation, roundtrip.Generation);
        Assert.Equal(current.History.SignIns, roundtrip.SignIns);
        var body = Aeds.Decode(packet, FrameType.AdminSignInHistory);
        Assert.Equal((37, current.History.Generation, 1, (byte)AdminSignInState.Current),
            (body.Length, BinaryPrimitives.ReadInt64LittleEndian(body), BinaryPrimitives.ReadInt32LittleEndian(body[8..]), body[^1]));
        Assert.Throws<ProtocolException>(() => Wire.EncodeAdminSignInHistorySnapshot(new(1, [new(1, 5, 3, AdminSignInState.Expired)])));

        await fixture.Exec("update public.blog_user set enabled=false where id=$1", owner);
        await Denied(() => store.RecentSignIns(ownerToken, ct));
    }

    [PostgresFact]
    public async Task TracksMultiDeviceLogoutAndNaturalExpiryWithoutRevokingSiblingSession()
    {
        await using var fixture = await ScratchDatabase.CreateTimed(out var ct);
        var (gate, store) = OpenStore(fixture);
        var (owner, cred) = await AddAdmin(fixture, "history-transitions", ct);
        var expiredToken = await Record(fixture, owner, cred, ct);
        var expiry = DateTimeOffset.FromUnixTimeSeconds(DateTimeOffset.UtcNow.ToUnixTimeSeconds()).AddMinutes(-5);
        await fixture.InTx(async (db, adjust) =>
        {
            await FixtureSql.ExecuteAsync(db, adjust, ct, """
                update public.admin_sign_in h set started_at=$3,expires_at=$2
                from public.user_session s where s.digest=$1 and s.user_id=h.principal_id and s.sign_in_id=h.id
                """, Digest(expiredToken), expiry, expiry.AddMinutes(-10));
            await FixtureSql.ExecuteAsync(db, adjust, ct, "update public.user_session set expires_at=$2 where digest=$1", Digest(expiredToken), expiry);
        }, ct);
        await Denied(() => store.RecentSignIns(expiredToken, ct));

        var firstActiveToken = await Record(fixture, owner, cred, ct);
        var historyAfterExpiry = (await store.RecentSignIns(firstActiveToken, ct)).History;
        var expired = Assert.Single(historyAfterExpiry.SignIns, row => row.State == AdminSignInState.Expired);
        Assert.Equal((expiry.AddMinutes(-10).ToUnixTimeMilliseconds(), expiry.ToUnixTimeMilliseconds(), expiry.ToUnixTimeMilliseconds()),
            (expired.StartedAt, expired.ExpiresAt, expired.EndedAt));

        var secondActiveToken = await Record(fixture, owner, cred, ct);
        // Logging out firstActiveToken retires ONLY firstActiveToken, keeping secondActiveToken live.
        await gate.SignOut(firstActiveToken, ct);
        await Denied(() => store.RecentSignIns(firstActiveToken, ct));
        var beforeLogout = (await store.RecentSignIns(secondActiveToken, ct)).History;
        var active = Assert.Single(beforeLogout.SignIns, row => row.State == AdminSignInState.Current);
        Assert.Equal(0L, active.EndedAt);
        Assert.True(active.ExpiresAt > active.StartedAt);
        var endedFirst = Assert.Single(beforeLogout.SignIns, row => row.State == AdminSignInState.Ended);
        Assert.InRange(endedFirst.EndedAt, endedFirst.StartedAt, endedFirst.ExpiresAt - 1);
        await gate.SignOut(secondActiveToken, ct);
        await Denied(() => store.RecentSignIns(secondActiveToken, ct));

        var renewedToken = await Record(fixture, owner, cred, ct);
        var afterLogout = (await store.RecentSignIns(renewedToken, ct)).History;
        var ended = afterLogout.SignIns.Where(row => row.State == AdminSignInState.Ended).ToArray();
        Assert.Equal(2, ended.Length);
        Assert.Contains(endedFirst, ended);
        Assert.Contains(ended, row => row.StartedAt == active.StartedAt && row.ExpiresAt == active.ExpiresAt);
        Assert.Contains(expired, afterLogout.SignIns);
        var beforeRevocation = Assert.Single(afterLogout.SignIns, row => row.State == AdminSignInState.Current);

        await fixture.InTx(async (db, revoke) =>
        {
            await FixtureSql.ExecuteAsync(db, revoke, ct, "update public.blog_user set generation=generation+1,generation_changed_at=clock_timestamp() where id=$1", owner);
            await AdminSignInHistory.RetireAsync(db, revoke, owner, null, ct);
        }, ct);
        await Denied(() => store.RecentSignIns(renewedToken, ct));
        var afterRevocation = (await store.RecentSignIns(await Record(fixture, owner, cred, ct), ct)).History;
        Assert.Equal(2L, afterRevocation.Generation);
        Assert.Contains(afterRevocation.SignIns, row => row.State == AdminSignInState.Ended &&
            row.StartedAt == beforeRevocation.StartedAt && row.ExpiresAt == beforeRevocation.ExpiresAt);
    }

    [PostgresFact]
    public async Task KeepsOnlyTheFiftyMostRecentEndedSignInsPerPrincipal()
    {
        await using var fixture = await ScratchDatabase.CreateTimed(out var ct);
        var (gate, store) = OpenStore(fixture);
        var (owner, ownerCred) = await AddAdmin(fixture, "history-retention", ct);
        var (other, otherCred) = await AddAdmin(fixture, "history-retention-other", ct);
        var otherToken = await Record(fixture, other, otherCred, ct);
        var first = await Record(fixture, owner, ownerCred, ct);
        var oldest = await fixture.Scalar<long>("select sign_in_id from public.user_session where digest=$1", Digest(first));
        await gate.SignOut(first, ct);

        var latest = "";
        for (var index = 0; index < 51; index++)
        {
            if (latest.Length > 0) await gate.SignOut(latest, ct);
            latest = await Record(fixture, owner, ownerCred, ct);
        }
        var observed = (await store.RecentSignIns(latest, ct)).History;
        Assert.Equal(50, observed.SignIns.Count);
        Assert.Equal(Assert.Single(observed.SignIns, row => row.State == AdminSignInState.Current), observed.SignIns[0]);
        Assert.All(observed.SignIns.Where(row => row.State != AdminSignInState.Current), row => Assert.Equal(AdminSignInState.Ended, row.State));
        Assert.Single((await store.RecentSignIns(otherToken, ct)).History.SignIns);
        Assert.True(await fixture.Scalar<bool>("select count(*)=50 and min(id)>$2 from public.admin_sign_in where principal_id=$1", owner, oldest));
    }

    private static (AdminSessionGate Gate, AdminSignInHistoryStore Store) OpenStore(ScratchDatabase fixture)
    {
        var gate = new AdminSessionGate(fixture.DataSource, null);
        return (gate, new AdminSignInHistoryStore(gate));
    }

    private static async Task<(Guid Id, byte[] Credential)> AddAdmin(ScratchDatabase fixture, string handle, CancellationToken ct)
    {
        var principal = Guid.NewGuid();
        var credential = RandomNumberGenerator.GetBytes(32);
        await fixture.AdminPrincipalAsync(principal, handle, ct: ct);
        await fixture.Exec("""
            insert into public.passkey_credential(credential_id,user_id,public_key,sign_count,backup_eligible,backed_up)
            values($1,$2,$3,0,false,false)
            """, credential, principal, new byte[] { 1 });
        return (principal, credential);
    }

    private static Task<string> Record(ScratchDatabase fixture, Guid principal, byte[] credential, CancellationToken ct) =>
        fixture.InTx(async (db, transaction) =>
        {
            var token = NewToken();
            var generation = (long)(await FixtureSql.ScalarAsync(db, transaction, ct,
                "select generation from public.blog_user where id=$1 for update", principal))!;
            var expires = new DateTimeOffset((DateTime)(await FixtureSql.ScalarAsync(db, transaction, ct,
                "select date_trunc('milliseconds', clock_timestamp() + interval '8 hours')"))!);
            var signInId = await AdminSignInHistory.RecordEntryAsync(db, transaction, principal, expires, ct);
            await FixtureSql.ExecuteAsync(db, transaction, ct, """
                insert into public.user_session(digest,user_id,generation,expires_at,passkey_credential_id,sign_in_id)
                values($1,$2,$3,$4,$5,$6)
                """, Digest(token), principal, generation, expires, credential, signInId);
            return token;
        }, ct);

    private static string NewToken() => Convert.ToHexStringLower(RandomNumberGenerator.GetBytes(32));
    private static byte[] Digest(string token) => Store.TokenDigest(token)!;
}
