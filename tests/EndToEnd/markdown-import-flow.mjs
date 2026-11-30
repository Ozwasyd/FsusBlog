import assert from 'node:assert/strict'
import { decodeFrame } from '../../src/Contracts/aeds.ts'
import { decodeArticleCommand, FrameType, WireRoutes } from '../../src/Contracts/wire.generated.ts'
import { readDraft } from './browser-authoring-fixture.mjs'
import { readMarkdownDownload } from './markdown-export-flow.mjs'
import { waitForPathResponse } from './response-wait-fixture.mjs'
import * as loc from './role-locators.mjs'

export async function exerciseMarkdownImport({ page, origin, bytes, title, body }) {
  const button = name => loc.exactButton(page, name)
  const titleInput = loc.exactLabel(page, 'Title')
  const bodyInput = loc.exactLabel(page, 'Body')
  const launcher = button('Import Markdown')
  const importer = loc.exactRegion(page, 'Import Markdown')
  const action = name => loc.exactButton(importer, name)
  const save = button('Save draft')
  const isSave = request => request.method() === 'POST' && new URL(request.url()).pathname === WireRoutes.Save
  const saveRequests = []
  const recordSave = request => { if (isSave(request)) saveRequests.push(request) }
  page.on('request', recordSave)

  async function expectBlank() {
    assert.equal(await titleInput.inputValue(), '')
    assert.equal(await bodyInput.inputValue(), '')
    assert.equal(await save.isEnabled(), false)
    assert.equal(saveRequests.length, 0, 'Loading local Markdown must not save a draft.')
  }
  async function chooseFile(buffer, name = 'article.md') {
    await loc.exactLabel(importer, 'Markdown file').setInputFiles({
      name, mimeType: 'text/markdown', buffer,
    })
  }
  async function cancelImport() {
    await action('Cancel import').click()
    await importer.waitFor({ state: 'hidden' })
    await expectBlank()
  }

  try {
    await loc.exactHeading(page, 'New article').waitFor()
    await launcher.waitFor()
    await expectBlank()

    const exported = bytes.toString('utf8')
    const malformed = exported.replace(/^title: .*$/mu, 'title: "unterminated')
    assert.notEqual(malformed, exported)
    await launcher.click()
    await loc.exactLabel(importer, 'Title for plain Markdown').fill('Must not downgrade a named export')
    await loc.exactLabel(importer, 'Markdown to import').fill(malformed)
    await action('Load into draft').click()
    await importer.getByRole('alert').waitFor()
    await cancelImport()

    await launcher.click()
    await chooseFile(Buffer.from([0xc3, 0x28]))
    await importer.getByRole('alert').waitFor()
    await cancelImport()

    await launcher.click()
    await chooseFile(Buffer.from('Plain Chinese story body.\n', 'utf8'), '梦.md')
    const importerTitle = loc.exactLabel(importer, 'Title for plain Markdown')
    await page.waitForFunction(({ id, value }) => document.getElementById(id)?.value === value,
      { id: await importerTitle.getAttribute('id'), value: '梦' })
    await importerTitle.focus()
    await importerTitle.evaluate(node => {
      node.dispatchEvent(new CompositionEvent('compositionstart', { bubbles: true, data: '' }))
      node.dispatchEvent(new CompositionEvent('compositionupdate', { bubbles: true, data: 'meng' }))
    })
    assert.equal(await importer.isVisible(), true, 'IME composition inside Import Markdown must not unmount the panel.')
    await importerTitle.evaluate(node => {
      node.dispatchEvent(new CompositionEvent('compositionend', { bubbles: true, data: '梦' }))
    })
    await cancelImport()

    await launcher.click()
    await chooseFile(bytes)
    await expectBlank()
    assert.equal(await page.evaluate(() => document.documentElement.scrollWidth), 375)
    const sourceId = await loc.exactLabel(importer, 'Markdown to import').getAttribute('id')
    await page.waitForFunction(({ id, value }) => document.getElementById(id)?.value === value,
      { id: sourceId, value: exported.replace(/\r\n?/gu, '\n') })
    await action('Load into draft').click()
    await importer.waitFor({ state: 'hidden' })
    await launcher.waitFor({ state: 'visible' })
    assert.equal(await titleInput.inputValue(), title)
    assert.equal(await bodyInput.inputValue(), body.replace(/\r\n?/gu, '\n'))
    assert.equal(saveRequests.length, 0)
    await loc.exactLink(page, 'Back').click()
    await loc.exactText(page, 'Discard unsaved changes?').waitFor()
    await button('Keep writing').click()
    assert.equal(await titleInput.inputValue(), title)

    const [response] = await Promise.all([
      waitForPathResponse(page, () => WireRoutes.Save, 'POST'),
      save.click(),
    ])
    const request = response.request().postDataBuffer()
    assert(request)
    const command = decodeArticleCommand(decodeFrame(request, FrameType.ArticleCommand).payload)
    assert.deepEqual({ id: command.id, revision: command.expectedRevision, title: command.title, body: command.body },
      { id: 0, revision: 0n, title, body })
    const draft = await readDraft(response)
    assert(draft.id > 0)
    assert.equal(draft.published, false)
    assert.deepEqual({ title: draft.title, body: draft.body }, { title, body })
    assert.equal(saveRequests.length, 1)
    await page.waitForURL(origin + '/admin/articles/edit/' + draft.id)
    await page.reload()
    await loc.exactHeading(page, 'Edit article').waitFor()
    assert.equal(await titleInput.inputValue(), title)
    assert.equal(await bodyInput.inputValue(), body.replace(/\r\n?/gu, '\n'))
    await launcher.waitFor({ state: 'visible' })

    await button('Inspector').click()
    const downloaded = await readMarkdownDownload(page, button('Download saved Markdown'), body)
    assert.equal(downloaded.title, title)
    assert.equal(downloaded.revision, draft.revision)
    await page.keyboard.press('Escape')
    await launcher.waitFor({ state: 'visible' })

    const yamlTitle = 'YAML Frontmatter Import'
    const yamlBody = 'Imported body after frontmatter.'
    const yamlBytes = Buffer.from(`---\ntitle: "${yamlTitle}"\ntags:\n  - demo\n---\n\n${yamlBody}`, 'utf8')
    await launcher.click()
    await loc.exactText(importer, 'Loading replaces the current draft title and body. Save to update the server.').waitFor()
    await chooseFile(yamlBytes, 'frontmatter.md')
    await page.waitForFunction(({ id, value }) => document.getElementById(id)?.value === value,
      { id: await importerTitle.getAttribute('id'), value: yamlTitle })
    await action('Load into draft').click()
    await importer.waitFor({ state: 'hidden' })
    assert.equal(await titleInput.inputValue(), yamlTitle)
    assert.equal(await bodyInput.inputValue(), yamlBody)
    assert.equal(saveRequests.length, 1)

    const [replacedResponse] = await Promise.all([
      waitForPathResponse(page, () => WireRoutes.Save, 'POST'),
      save.click(),
    ])
    const replacedDraft = await readDraft(replacedResponse)
    assert.equal(replacedDraft.id, draft.id)
    assert.equal(replacedDraft.title, yamlTitle)
    assert.equal(replacedDraft.body, yamlBody)
    assert.equal(saveRequests.length, 2)
    return replacedDraft
  } finally {
    page.off('request', recordSave)
  }
}
