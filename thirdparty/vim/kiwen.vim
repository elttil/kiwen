" kiwen: only the 16 terminal colours, so it follows the active theme.
" A light theme's 0-15 are all dark, so a band is a reversed foreground.
" The kiwen terminal draws bold 0-7 as 8-15, so nothing is bold.

hi clear
if exists('syntax_on')
  syntax reset
endif
let g:colors_name = 'kiwen'

hi Normal       ctermfg=NONE ctermbg=NONE cterm=NONE

hi Comment      ctermfg=8    ctermbg=NONE cterm=NONE
hi Constant     ctermfg=6    ctermbg=NONE cterm=NONE
hi String       ctermfg=2    ctermbg=NONE cterm=NONE
hi Character    ctermfg=2    ctermbg=NONE cterm=NONE
hi Identifier   ctermfg=NONE ctermbg=NONE cterm=NONE
hi Function     ctermfg=4    ctermbg=NONE cterm=NONE
hi Statement    ctermfg=5    ctermbg=NONE cterm=NONE
hi PreProc      ctermfg=12   ctermbg=NONE cterm=NONE
hi Type         ctermfg=3    ctermbg=NONE cterm=NONE
hi Special      ctermfg=6    ctermbg=NONE cterm=NONE
hi SpecialComment ctermfg=8  ctermbg=NONE cterm=NONE
hi Delimiter    ctermfg=NONE ctermbg=NONE cterm=NONE
hi Underlined   ctermfg=4    ctermbg=NONE cterm=underline
hi Ignore       ctermfg=0    ctermbg=NONE cterm=NONE
hi Error        ctermfg=1    ctermbg=NONE cterm=reverse
hi Todo         ctermfg=3    ctermbg=NONE cterm=NONE
hi Added        ctermfg=2    ctermbg=NONE cterm=NONE
hi Changed      ctermfg=4    ctermbg=NONE cterm=NONE
hi Removed      ctermfg=1    ctermbg=NONE cterm=NONE

hi LineNr       ctermfg=0    ctermbg=NONE cterm=NONE
hi CursorLineNr ctermfg=3    ctermbg=NONE cterm=NONE
hi CursorLine   ctermfg=NONE ctermbg=NONE cterm=NONE
hi CursorColumn ctermfg=0    ctermbg=NONE cterm=reverse
hi ColorColumn  ctermfg=0    ctermbg=NONE cterm=reverse
hi SignColumn   ctermfg=8    ctermbg=NONE cterm=NONE
hi FoldColumn   ctermfg=0    ctermbg=NONE cterm=NONE
hi Folded       ctermfg=8    ctermbg=NONE cterm=NONE
hi NonText      ctermfg=0    ctermbg=NONE cterm=NONE
hi EndOfBuffer  ctermfg=0    ctermbg=NONE cterm=NONE
hi SpecialKey   ctermfg=0    ctermbg=NONE cterm=NONE
hi Conceal      ctermfg=8    ctermbg=NONE cterm=NONE
hi VertSplit    ctermfg=0    ctermbg=NONE cterm=NONE
hi MatchParen   ctermfg=3    ctermbg=NONE cterm=NONE

" The status line is text on the window's own background: a band would be
" the brightest thing on screen.
hi StatusLine       ctermfg=7 ctermbg=NONE cterm=NONE
hi StatusLineNC     ctermfg=8 ctermbg=NONE cterm=NONE
hi StatusLineTerm   ctermfg=7 ctermbg=NONE cterm=NONE
hi StatusLineTermNC ctermfg=8 ctermbg=NONE cterm=NONE
hi TabLine      ctermfg=0    ctermbg=NONE cterm=reverse
hi TabLineFill  ctermfg=0    ctermbg=NONE cterm=reverse
hi TabLineSel   ctermfg=8    ctermbg=NONE cterm=reverse
hi WildMenu     ctermfg=1    ctermbg=NONE cterm=reverse

hi Visual       ctermfg=8    ctermbg=NONE cterm=reverse
hi VisualNOS    ctermfg=8    ctermbg=NONE cterm=reverse
hi Search       ctermfg=3    ctermbg=NONE cterm=reverse
hi CurSearch    ctermfg=1    ctermbg=NONE cterm=reverse
hi IncSearch    ctermfg=1    ctermbg=NONE cterm=reverse
hi QuickFixLine ctermfg=3    ctermbg=NONE cterm=NONE

hi Pmenu        ctermfg=8    ctermbg=NONE cterm=reverse
hi PmenuSel     ctermfg=1    ctermbg=NONE cterm=reverse
hi PmenuSbar    ctermfg=8    ctermbg=NONE cterm=reverse
hi PmenuThumb   ctermfg=0    ctermbg=NONE cterm=reverse

hi DiffAdd      ctermfg=2    ctermbg=NONE cterm=reverse
hi DiffChange   ctermfg=4    ctermbg=NONE cterm=reverse
hi DiffDelete   ctermfg=1    ctermbg=NONE cterm=reverse
hi DiffText     ctermfg=3    ctermbg=NONE cterm=reverse

hi Directory    ctermfg=4    ctermbg=NONE cterm=NONE
hi Title        ctermfg=3    ctermbg=NONE cterm=NONE
hi ErrorMsg     ctermfg=1    ctermbg=NONE cterm=reverse
hi WarningMsg   ctermfg=3    ctermbg=NONE cterm=NONE
hi ModeMsg      ctermfg=8    ctermbg=NONE cterm=NONE
hi MoreMsg      ctermfg=2    ctermbg=NONE cterm=NONE
hi Question     ctermfg=2    ctermbg=NONE cterm=NONE

hi SpellBad     ctermfg=1    ctermbg=NONE cterm=underline
hi SpellCap     ctermfg=4    ctermbg=NONE cterm=underline
hi SpellLocal   ctermfg=6    ctermbg=NONE cterm=underline
hi SpellRare    ctermfg=5    ctermbg=NONE cterm=underline

" static and struct read as keywords, not as types.
hi link StorageClass   Statement
hi link Structure      Statement
hi link CursorLineFold FoldColumn
hi link CursorLineSign SignColumn
hi link MessageWindow  Pmenu
hi link PopupNotification Pmenu
hi link PopupSelected  PmenuSel
hi link PmenuMatch     Pmenu
hi link PmenuMatchSel  PmenuSel
hi link PmenuKind      Pmenu
hi link PmenuKindSel   PmenuSel
hi link PmenuExtra     Pmenu
hi link PmenuExtraSel  PmenuSel
hi link ToolbarLine    TabLineFill
hi link ToolbarButton  TabLineSel
