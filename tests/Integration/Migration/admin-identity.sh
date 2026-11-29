#!/usr/bin/env bash
set -euo pipefail
umask 077

source "$(dirname -- "$0")/identity-schema-fixture.sh"
start_identity_fixture admin-identity admin 'administrator identity'

# Verify a regular reader account coexists with an administrator account in unified blog_user.
"${migrate[@]}" operator reader-fixture > /dev/null

first=$("${migrate[@]}" admin-identity bootstrap identity-fixture)
[[ "$first" =~ ^[0-9a-f]{64}$ ]]
first_digest=$(pg_fixture_sha256_hex "$first")
[[ $("${query[@]}" "SELECT count(*) FROM public.login_ticket t JOIN public.blog_user u ON u.id=t.user_id WHERE u.name='identity-fixture' AND u.role='admin' AND encode(t.digest, 'hex') = '$first_digest'") == 1 ]]
unset first
expect_identity_rejection 'Expected bootstrap to reject an extra permission argument.' \
    "${migrate[@]}" admin-identity bootstrap invalid-fixture article.write
[[ $("${query[@]}" "SELECT count(*) FROM public.blog_user WHERE role='admin'") == 1 ]]

# Verify offline promote and demote role transitions.
"${migrate[@]}" admin-identity promote reader-fixture
[[ $("${query[@]}" "SELECT role, generation FROM public.blog_user WHERE name='reader-fixture'") == 'admin|2' ]]
"${migrate[@]}" admin-identity demote reader-fixture
[[ $("${query[@]}" "SELECT role, generation FROM public.blog_user WHERE name='reader-fixture'") == 'user|3' ]]

add_pending_session_and_challenge() {
    "${query[@]}" "INSERT INTO public.user_session(digest,user_id,generation,expires_at,passkey_credential_id)
        SELECT decode(repeat('ab',32),'hex'), u.id, u.generation, now()+interval '1 minute',
               (SELECT credential_id FROM public.passkey_credential WHERE user_id=u.id LIMIT 1)
        FROM public.blog_user u WHERE u.name='identity-fixture';
        INSERT INTO public.passkey_challenge(digest,user_id,generation,binding_digest,options,expires_at)
        SELECT decode(repeat('cd',32),'hex'), id, generation, decode(repeat('ef',32),'hex'), '{}', now()+interval '1 minute'
        FROM public.blog_user WHERE name='identity-fixture'"
}

"${query[@]}" "INSERT INTO public.passkey_subject(user_id,user_handle)
    SELECT id, decode(repeat('11',32),'hex') FROM public.blog_user WHERE name='identity-fixture';
    INSERT INTO public.passkey_credential(credential_id,user_id,public_key,sign_count,backup_eligible,backed_up)
    SELECT decode('01','hex'), id, decode('02','hex'), 0, false, false FROM public.blog_user WHERE name='identity-fixture'"
add_pending_session_and_challenge
replacement=$("${migrate[@]}" admin-identity rotate-passkey identity-fixture)
[[ "$replacement" =~ ^[0-9a-f]{64}$ ]]
replacement_digest=$(pg_fixture_sha256_hex "$replacement")
[[ "$replacement_digest" != "$first_digest" ]]
[[ $("${query[@]}" "SELECT count(*) FROM public.login_ticket t JOIN public.blog_user u ON u.id=t.user_id WHERE u.name='identity-fixture' AND u.generation=2 AND encode(t.digest, 'hex')='$replacement_digest'") == 1 ]]
unset replacement first_digest replacement_digest
[[ $("${query[@]}" "SELECT count(*) FROM public.user_session s JOIN public.blog_user u ON u.id=s.user_id WHERE u.name='identity-fixture'") == 0 ]]
[[ $("${query[@]}" "SELECT count(*) FROM public.passkey_challenge c JOIN public.blog_user u ON u.id=c.user_id WHERE u.name='identity-fixture'") == 0 ]]
[[ $("${query[@]}" "SELECT count(*) FROM public.passkey_credential c JOIN public.blog_user u ON u.id=c.user_id WHERE u.name='identity-fixture'") == 0 ]]

"${query[@]}" "INSERT INTO public.passkey_credential(credential_id,user_id,public_key,sign_count,backup_eligible,backed_up)
    SELECT decode('03','hex'), id, decode('04','hex'), 0, false, false FROM public.blog_user WHERE name='identity-fixture'"

# Test step-up, moderation claim, and sign-in history constraints.
add_pending_session_and_challenge
"${query[@]}" "INSERT INTO public.admin_step_up
    SELECT decode(repeat('01',32),'hex'),user_id,digest,generation,1,decode(repeat('ff',32),'hex'),'{}',now()+interval '2 minutes',1
    FROM public.user_session;
    INSERT INTO public.admin_step_up
    SELECT decode(repeat('02',32),'hex'),user_id,digest,generation,1,decode(repeat('ff',32),'hex'),NULL,now()+interval '45 seconds',2
    FROM public.user_session"
expect_identity_rejection 'Expected independent step-up proofs to be bounded per session.' \
    "${query[@]}" "INSERT INTO public.admin_step_up
    SELECT decode(repeat('03',32),'hex'),user_id,digest,generation,1,decode(repeat('ff',32),'hex'),NULL,now()+interval '45 seconds',2
    FROM public.user_session"
rg -qF 'admin_step_up_session_digest_kind_key' "$scratch/rejection.log"
expect_identity_rejection 'Expected the database to reject options on a proof.' \
    "${query[@]}" "UPDATE public.admin_step_up SET options='{}' WHERE kind=2"
rg -qF 'check constraint' "$scratch/rejection.log"

"${query[@]}" "DELETE FROM public.user_session;
    WITH sign_in AS (
        INSERT INTO public.admin_sign_in(principal_id,started_at,expires_at)
        SELECT id,statement_timestamp()-interval '1 minute',statement_timestamp()+interval '1 hour' FROM public.blog_user WHERE name='identity-fixture'
        RETURNING principal_id,id,expires_at
    )
    INSERT INTO public.user_session(digest,user_id,generation,expires_at,passkey_credential_id,sign_in_id)
    SELECT decode(repeat('ab',32),'hex'),i.principal_id,u.generation,i.expires_at,decode('03','hex'),i.id
    FROM sign_in i JOIN public.blog_user u ON u.id=i.principal_id;
    INSERT INTO public.blog_user(id,name,role,enabled,generation)
    VALUES('99999999-9999-9999-9999-999999999999','other-owner','admin',false,1)"
expect_identity_rejection 'Expected sign-in history links to require the same administrator account.' \
    "${query[@]}" "INSERT INTO public.user_session(digest,user_id,generation,expires_at,sign_in_id)
    SELECT decode(repeat('bc',32),'hex'),'99999999-9999-9999-9999-999999999999',1,expires_at,id
    FROM public.admin_sign_in"
rg -qF 'user_session_sign_in_fkey' "$scratch/rejection.log"
"${query[@]}" "DELETE FROM public.blog_user WHERE name='other-owner'"
expect_identity_rejection 'Expected history to reject an end after the session deadline.' \
    "${query[@]}" "UPDATE public.admin_sign_in SET ended_at=expires_at+interval '1 second'"
rg -qF 'check constraint' "$scratch/rejection.log"

"${migrate[@]}" admin-identity revoke-all identity-fixture
[[ $("${query[@]}" "SELECT count(*) FROM public.passkey_credential c JOIN public.blog_user u ON u.id=c.user_id WHERE u.name='identity-fixture'") == 1 ]]
[[ $("${query[@]}" "SELECT count(*) FROM public.login_ticket t JOIN public.blog_user u ON u.id=t.user_id WHERE u.name='identity-fixture'") == 0 ]]
[[ $("${query[@]}" "SELECT count(*) FROM public.user_session s JOIN public.blog_user u ON u.id=s.user_id WHERE u.name='identity-fixture'") == 0 ]]
[[ $("${query[@]}" 'SELECT ended_at>=started_at AND ended_at<expires_at FROM public.admin_sign_in') == t ]]

"${query[@]}" "WITH sign_in AS (
        INSERT INTO public.admin_sign_in(principal_id,started_at,expires_at)
        SELECT id,statement_timestamp()-interval '2 hours',statement_timestamp()-interval '1 hour' FROM public.blog_user WHERE name='identity-fixture'
        RETURNING principal_id,id,expires_at
    )
    INSERT INTO public.user_session(digest,user_id,generation,expires_at,passkey_credential_id,sign_in_id)
    SELECT decode(repeat('ab',32),'hex'),i.principal_id,u.generation,i.expires_at,decode('03','hex'),i.id
    FROM sign_in i JOIN public.blog_user u ON u.id=i.principal_id"
"${migrate[@]}" admin-identity disable identity-fixture
[[ $("${query[@]}" 'SELECT ended_at=expires_at FROM public.admin_sign_in ORDER BY id DESC LIMIT 1') == t ]]
[[ $("${query[@]}" "SELECT count(*) FROM public.passkey_credential c JOIN public.blog_user u ON u.id=c.user_id WHERE u.name='identity-fixture'") == 0 ]]
[[ $("${query[@]}" "SELECT count(*) FROM public.blog_user WHERE name='identity-fixture' AND role='admin' AND NOT enabled AND generation=4") == 1 ]]
[[ $("${query[@]}" "SELECT count(*) FROM public.blog_user WHERE name='reader-fixture' AND role='user' AND enabled AND generation=3") == 1 ]]
audit=$("${query[@]}" "SELECT string_agg(action, ',' ORDER BY id) FROM public.admin_identity_audit WHERE actor=session_user::text")
[[ "$audit" == 'bootstrap,promote,demote,rotate-passkey,revoke-all,disable' ]]
printf '%s\n' 'Verified unified administrator schema, bootstrap, promote/demote, step-up cascade, sign-in history, credential rotation, revocation, and database actor audit.'
