import { encodeFrame, ProtocolError } from './aeds.ts';
import { strictUtf8ByteLength } from './binary.ts';
import { proveAndSubmitAdminPow } from './admin-step-up.ts';
import { request } from './client.ts';
import { decodeSitePage, sitePages, type SitePageSlug } from './site-pages.ts';
import { decodeAdminSitePageRevision, decodeAdminSitePages, encodeAdminSitePagePublish, type AdminSitePagePublish } from './wire-records-admin.generated.ts';
import { FrameType, WireHeaders, WireLimits, WireRoutes } from './wire-constants.generated.ts';

const slugs = ['about', 'privacy', 'guidelines', 'copyright'] as const;

export const sitePageUtf8ByteLength = strictUtf8ByteLength;

export function readAdminSitePages(signal: AbortSignal) {
  return request(WireRoutes.AdminSitePages, FrameType.AdminSitePages, (payload, headers) => {
    const { configuredMask } = decodeAdminSitePages(payload);
    if (configuredMask < 0 || configuredMask > 15) throw new ProtocolError('Invalid site page configuration states');
    return {
      editor: headers.get(WireHeaders.AdminSitePageEditor) === '1',
      pages: slugs.map((slug, index) => ({ slug, title: sitePages[slug], configured: Boolean(configuredMask & (1 << index)) })),
    };
  }, signal);
}

export function readSitePageRevision(slug: SitePageSlug, signal: AbortSignal) {
  return request(WireRoutes.AdminSitePageRevision.replace('{slug}', slug), FrameType.AdminSitePageRevision, payload => {
    const page = decodeAdminSitePageRevision(payload);
    if (page.slug !== slug || page.revision < 0n || !/^[a-f0-9]{96}$/.test(page.digest) || !validPageMarkdown(page.markdown))
      throw new ProtocolError('Invalid administrator site page revision');
    return page;
  }, signal);
}

export function validPageMarkdown(markdown: string): boolean {
  if (markdown.length > WireLimits.PageContentChars) return false;
  const bytes = sitePageUtf8ByteLength(markdown);
  return bytes >= 0 && bytes <= WireLimits.PageContentBytes;
}

export function publishAdminSitePage(intent: AdminSitePagePublish, signal: AbortSignal): Promise<void> {
  if (!validPageMarkdown(intent.markdown)) throw new ProtocolError('Invalid site page Markdown');
  return proveAndSubmitAdminPow({
    begin: WireRoutes.AdminSitePageStepUpBegin,
    complete: WireRoutes.AdminSitePageStepUpComplete,
    pow: WireRoutes.AdminSitePagePow,
    submit: WireRoutes.AdminSitePagePublish,
  }, encodeFrame(FrameType.AdminSitePagePublish, encodeAdminSitePagePublish(intent)), signal);
}

export function readAdminSitePage(slug: SitePageSlug, signal: AbortSignal) {
  return request(WireRoutes.AdminSitePage.replace('{slug}', slug), FrameType.PageContent, payload => {
    const page = decodeSitePage(payload);
    if (page.slug !== slug) throw new ProtocolError('Administrator page does not match the request');
    return page;
  }, signal);
}
