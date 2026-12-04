export function readerPreferences(
  root: HTMLElement,
  name: 'locale' | 'theme',
  select: (value: string) => void,
  signal: AbortSignal,
) {
  const controls = root.querySelectorAll<HTMLElement>(`[data-reader-preference="${name}"]`)
  const radios: HTMLInputElement[] = []
  const menus: Array<{ trigger: HTMLButtonElement; items: HTMLButtonElement[] }> = []
  for (const control of controls) {
    const radioGroup = [...control.querySelectorAll<HTMLInputElement>('input[type=radio]')]
    radios.push(...radioGroup)
    for (const radio of radioGroup) {
      radio.addEventListener('change', () => { if (radio.checked) select(radio.value) }, { signal })
    }
    const trigger = control.querySelector<HTMLButtonElement>('[aria-haspopup="menu"]')
    const menu = control.querySelector<HTMLElement>('[role=menu]')
    if (!trigger || !menu) continue
    const items = [...menu.querySelectorAll<HTMLButtonElement>('[role=menuitemradio]')]
    menus.push({ trigger, items })
    function show(open: boolean, focus?: number) {
      menu!.hidden = !open
      trigger!.setAttribute('aria-expanded', String(open))
      if (focus !== undefined) items[focus].focus()
    }
    trigger.addEventListener('click', () => {
      show(Boolean(menu.hidden), menu.hidden ? Math.max(0, items.findIndex(item => item.getAttribute('aria-checked') === 'true')) : undefined)
    }, { signal })
    trigger.addEventListener('keydown', event => {
      if (!['ArrowDown', 'ArrowUp'].includes(event.key)) return
      event.preventDefault()
      show(true, event.key === 'ArrowDown' ? 0 : items.length - 1)
    }, { signal })
    for (const item of items) item.addEventListener('click', () => {
      select(item.dataset.readerOption!)
      show(false)
      trigger.focus()
    }, { signal })
    menu.addEventListener('keydown', event => {
      const position = items.indexOf(document.activeElement as HTMLButtonElement)
      switch (event.key) {
        case 'ArrowDown': items[(position + 1) % items.length].focus(); break
        case 'ArrowUp': items[(position + items.length - 1) % items.length].focus(); break
        case 'Home': items[0].focus(); break
        case 'End': items[items.length - 1].focus(); break
        case 'Escape': show(false); trigger.focus(); break
        default: return
      }
      event.preventDefault()
      event.stopPropagation()
    }, { signal })
    control.addEventListener('focusout', event => {
      if (!control.contains(event.relatedTarget as Node | null)) show(false)
    }, { signal })
    document.addEventListener('pointerdown', event => {
      if (!control.contains(event.target as Node)) show(false)
    }, { signal })
  }
  return (value: string) => {
    for (const radio of radios) radio.checked = radio.value === value
    for (const { trigger, items } of menus) {
      const selected = items.find(item => item.dataset.readerOption === value)
      if (selected) trigger.querySelector('.reader-preference-value')!.textContent = selected.textContent
      for (const item of items) item.setAttribute('aria-checked', String(item === selected))
    }
  }
}
