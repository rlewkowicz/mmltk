/// Reveal the theme control only once its behavior is available.
const theme = document.querySelector('#theme')
theme.hidden = false
/// Toggle the effective color scheme. A blocked storage write affects persistence only.
theme.onclick = () => {
  const root = document.documentElement
  const dark = root.dataset.theme ? root.dataset.theme === 'dark' : matchMedia('(prefers-color-scheme: dark)').matches
  root.dataset.theme = dark ? 'light' : 'dark'
  try { localStorage.setItem('theme', root.dataset.theme) } catch {}
}

/// Native modal shared by the search button and slash shortcut.
const dialog = document.querySelector('#lookup')
/// Search field that receives focus when the dialog opens.
const input = dialog.querySelector('input')
/// Announce lookup progress, result counts and failures to screen readers.
const statusLine = dialog.querySelector('p')
/// Ordered matches for the latest query, cleared before each lookup.
const list = dialog.querySelector('ol')
/// Toolbar entry point for search, hidden until JavaScript runs.
const search = document.querySelector('#search')
search.hidden = false
/// Open the dialog without loading the search index until the reader types.
search.onclick = () => dialog.showModal()
document.addEventListener('keydown', event => {
  if (event.key === 'Escape' && dialog.open) {
    // A search input otherwise consumes the first Escape to clear its value.
    event.preventDefault()
    dialog.close()
    return
  }
  if (event.key === 'Escape' && location.hash === '#sidebar' && !dialog.open) {
    location.hash = 'main'
  }
  if (event.key === '/' && event.target.tagName !== 'INPUT' && !dialog.open && !event.ctrlKey && !event.metaKey && !event.altKey) {
    event.preventDefault()
    search.click()
  }
})
/// Dismiss the dialog when a reader follows a result, including a same-page anchor.
list.onclick = event => {
  if (event.target.closest('a')) dialog.close()
}

/// Sequence number that invalidates pending searches even when the field is cleared.
let version = 0
/// Load Pagefind on demand and show excerpts for the first twenty matches.
/// Ignore late responses and failures from any earlier query.
input.oninput = async () => {
  const request = ++version
  const query = input.value.trim()
  list.replaceChildren()
  statusLine.textContent = query ? 'Searching…' : ''
  if (!query) return
  try {
    const pagefind = await import('/pagefind/pagefind.js')
    const { results } = await pagefind.search(query)
    if (request !== version) return
    const matches = await Promise.all(results.slice(0, 20).map(item => item.data()))
    if (request !== version) return
    statusLine.textContent = matches.length
      ? 'Showing ' + matches.length + ' of ' + results.length
      : 'No results. Try a shorter term or a symbol name.'
    const name = query.toLowerCase()
    /// Prefer exact declaration names over pages that only mention the type.
    const rank = item => {
      const title = item.meta.title?.toLowerCase()
      if (!item.meta.kind) return 0
      if (title === name) return 3
      if (title?.endsWith('::' + name)) return 2
      return 1
    }
    matches.sort((a, b) => rank(b) - rank(a))
    for (const match of matches) {
      const hit = match.sub_results?.[0] || match
      const row = document.createElement('li')
      const link = document.createElement('a')
      link.href = match.meta.kind ? match.url : hit.url
      link.textContent = match.meta.kind ? match.meta.title : hit.title || match.meta.title
      const excerpt = document.createElement('small')
      excerpt.textContent = match.meta.kind || hit.excerpt.replace(/<\/?mark>/g, '')
      link.append(excerpt)
      row.append(link)
      list.append(row)
    }
  } catch {
    if (request === version) statusLine.textContent = 'Search is unavailable. Browse the handbook or API reference.'
  }
}

/// Narrow the loaded topic or index without downloading the global search database.
const filter = document.querySelector('.api-filter')
if (filter) {
  filter.hidden = false
  /// Match a visible name or its declaring scope, independently of surrounding prose.
  const entries = Array.from(document.querySelectorAll('main .catalog tbody tr, main .symbols li'),
    row => [row, (row.cells?.[0] || row).textContent.toLowerCase()])
  /// Filter only existing rows and reveal matching implementation details on request.
  filter.querySelector('input').oninput = event => {
    const term = event.target.value.trim().toLowerCase()
    let count = 0
    for (const [row, label] of entries) {
      row.hidden = !label.includes(term)
      if (!row.hidden) count++
    }
    for (const group of document.querySelectorAll('main .symbols, main .catalog')) {
      const empty = !group.querySelector('tbody tr:not([hidden]), li:not([hidden])')
      const heading = group.previousElementSibling
      group.hidden = empty
      if (heading?.tagName === 'H2') heading.hidden = empty
      const details = group.closest('details')
      if (details) {
        details.hidden = empty
        details.open = Boolean(term && !empty)
      }
    }
    filter.querySelector('small').textContent = term ? count + ' of ' + entries.length : ''
  }
}

/// Map sections in the article to their links in the page contents.
const headings = new Map()
for (const link of document.querySelectorAll('.toc a')) {
  /// Resolve the decoded fragment without treating punctuation as a CSS selector.
  const target = document.getElementById(decodeURIComponent(link.hash.slice(1)))
  if (target) headings.set(target, link)
}
/// Highlight the first heading entering the reading area below the sticky header.
const observer = new IntersectionObserver(entries => {
  const visible = entries.find(entry => entry.isIntersecting)
  if (!visible) return
  document.querySelector('.toc [aria-current]')?.removeAttribute('aria-current')
  headings.get(visible.target).setAttribute('aria-current', 'location')
}, { rootMargin: '-70px 0px -50% 0px' })
for (const heading of headings.keys()) observer.observe(heading)
