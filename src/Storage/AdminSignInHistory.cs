using FsusBlog.V2.Contracts;
using NpgsqlTypes;

namespace FsusBlogV2.Storage;

internal static class AdminSignInHistory
{
    internal const int RetainedSignIns = WireLimits.AdminSignInHistoryMaxItems;

    internal static async Task<long> RecordEntryAsync(NpgsqlConnection db, NpgsqlTransaction tx, Guid principal,
        DateTimeOffset expiresAt, CancellationToken ct)
    {
        var id = (long)(await DatabaseSql.ScalarAsync(db, tx, ct, """
            with clock as (select date_trunc('milliseconds',clock_timestamp()) as now)
            insert into public.admin_sign_in(principal_id,started_at,expires_at)
            select $1,now,greatest(now+interval '1 millisecond',date_trunc('milliseconds',$2::timestamptz))
            from clock returning id
            """, principal, expiresAt))!;
        await CurrentSchema.ExecuteAsync(db, tx, ct, """
            delete from public.admin_sign_in
            where principal_id=$1
              and id in (select id from public.admin_sign_in where principal_id=$1 order by id desc offset $2)
              and not exists (select from public.user_session s where s.user_id=$1 and s.sign_in_id=admin_sign_in.id)
            """, principal, RetainedSignIns);
        return id;
    }

    internal static async Task RetireAsync(NpgsqlConnection db, NpgsqlTransaction tx, Guid? principal, byte[]? digest, CancellationToken ct)
    {
        if (principal is null && digest is null) throw new ArgumentException("A session owner or digest is required.");
        await CurrentSchema.ExecuteAsync(db, tx, ct, """
            with retired as (
                delete from public.user_session
                    where ($1::uuid is null or user_id=$1) and ($2::bytea is null or digest=$2)
                    returning user_id,sign_in_id
            )
            update public.admin_sign_in sign_in
            set ended_at=least(sign_in.expires_at,greatest(sign_in.started_at,date_trunc('milliseconds',clock_timestamp())))
            from retired where retired.sign_in_id is not null
                and sign_in.principal_id=retired.user_id and sign_in.id=retired.sign_in_id
                and sign_in.ended_at is null
            """,
            new NpgsqlParameter { NpgsqlDbType = NpgsqlDbType.Uuid, Value = (object?)principal ?? DBNull.Value },
            new NpgsqlParameter { NpgsqlDbType = NpgsqlDbType.Bytea, Value = (object?)digest ?? DBNull.Value });
    }

    internal static async Task RetireOthersAsync(NpgsqlConnection db, NpgsqlTransaction tx, Guid principal, byte[] keepDigest, CancellationToken ct)
    {
        await CurrentSchema.ExecuteAsync(db, tx, ct, """
            with retired as (
                delete from public.user_session
                    where user_id=$1 and digest<>$2
                    returning user_id,sign_in_id
            )
            update public.admin_sign_in sign_in
            set ended_at=least(sign_in.expires_at,greatest(sign_in.started_at,date_trunc('milliseconds',clock_timestamp())))
            from retired where retired.sign_in_id is not null
                and sign_in.principal_id=retired.user_id and sign_in.id=retired.sign_in_id
                and sign_in.ended_at is null
            """, principal, keepDigest);
    }
}
