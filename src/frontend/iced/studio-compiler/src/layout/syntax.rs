//! Shared source positions and HTML lexer. The caller supplies the syntax
//! accepted at a substitution. Installed layouts accept literal values only.
use std::collections::BTreeSet;
use std::fmt;
use std::ops::Range;
use std::rc::Rc;

/// Return a parsed value or a diagnostic string ready for the Studio caller.
pub type Result<T> = std::result::Result<T, String>;

/// Track a one-based location in an original Studio source file.
#[derive(Clone, Debug, Eq, PartialEq, Ord, PartialOrd)]
pub struct Span {
    /// Shared source name retained by cloned parser locations.
    pub file: Rc<str>,
    /// Line number starting at one and advanced by newline characters.
    pub line: usize,
    /// One-based character position within the current line.
    pub column: usize,
}

impl Span {
    /// Create a location at the first character of the named file.
    pub fn start(file: &str) -> Self {
        Self {
            file: file.into(),
            line: 1,
            column: 1,
        }
    }

    /// Prefix a diagnostic with this file and its current coordinates.
    pub fn error(&self, message: impl fmt::Display) -> String {
        format!("{self}: {message}")
    }
}

impl fmt::Display for Span {
    /// Format the source name followed by its line and column.
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}:{}:{}", self.file, self.line, self.column)
    }
}

/// Maximum supported nesting depth for recursive syntax.
pub const MAX_DEPTH: usize = 64;
/// Limit child-list iterations per cursor, including comments and whitespace discarded during
/// parsing.
const MAX_TEMPLATE_NODES: usize = 16384;

/// One parsed tag or text node parameterized by the syntax accepted for its content.
#[derive(Clone, Debug)]
pub struct Markup<T> {
    /// Source location at the start of the node.
    pub at: Span,
    /// Closing source location used for range reporting.
    pub end: Span,
    /// Remember separating whitespace when rendering inline siblings.
    pub preceded_by_space: bool,
    /// Element spelling used to choose the node's grammar and presentation.
    pub tag: String,
    /// Ordered attribute names and their parsed values.
    pub attrs: Vec<(String, T)>,
    /// Nested content in document order.
    pub children: Vec<Self>,
}

impl<T> Markup<T> {
    /// Borrow the value of a named attribute when present.
    pub fn get(&self, attr: &str) -> Option<&T> {
        self.attrs
            .iter()
            .find(|(name, _)| name == attr)
            .map(|(_, value)| value)
    }

    /// Require an attribute and locate any missing-value diagnostic at its node.
    pub fn need(&self, attr: &str) -> Result<&T> {
        self.get(attr)
            .ok_or_else(|| self.at.error(format!("<{}> requires '{attr}'", self.tag)))
    }
}
/// Require an ASCII letter first and only letters, digits or underscores afterward.
pub fn identifier(name: &str) -> bool {
    let mut chars = name.bytes();
    chars.next().is_some_and(|b| b.is_ascii_alphabetic())
        && chars.all(|b| b.is_ascii_alphanumeric() || b == b'_')
}

/// Advance through a borrowed source while tracking coordinates and parser limits.
pub struct Cursor<'a> {
    /// Location of the next unread character.
    pub at: Span,
    /// Unconsumed UTF-8 source beginning at the current position.
    pub rest: &'a str,
    /// Optional destination for comment byte ranges paired with the original input length.
    comments: Option<(usize, &'a mut Vec<Range<usize>>)>,
    /// Enable line comments while scanning controller whitespace.
    pub controller: bool,
    #[allow(dead_code)] // Used only for compiled substitutions.
    /// Count recursive expression parses since starting the current expression or action argument
    /// list.
    pub expr_parts: usize,
    /// Cumulative markup node count across recursive child lists.
    template_nodes: usize,
}

impl<'a> Cursor<'a> {
    /// Start scanning a source slice at an externally supplied location.
    pub fn new(at: Span, source: &'a str) -> Self {
        Self {
            at,
            rest: source,
            comments: None,
            controller: false,
            expr_parts: 0,
            template_nodes: 0,
        }
    }

    /// Borrow the unread source without advancing the scanner.
    pub fn rest(&self) -> &'a str {
        self.rest
    }

    #[allow(dead_code)] // Compiler cleanup only.
    /// Attach a borrowed vector for recording comment ranges relative to the current input.
    pub fn track_comments(mut self, ranges: &'a mut Vec<Range<usize>>) -> Self {
        self.comments = Some((self.rest.len(), ranges));
        self
    }

    /// Record a just-consumed comment's half-open byte range when tracking is enabled.
    fn comment(&mut self, bytes: usize) {
        if let Some((size, ranges)) = &mut self.comments {
            let end = *size - self.rest.len();
            ranges.push(end - bytes..end);
        }
    }

    /// Consume and record a complete HTML comment, returning false when no opening marker is
    /// present.
    pub fn html_comment(&mut self) -> Result<bool> {
        if !self.take("<!--") {
            return Ok(false);
        }
        let body = self.until("-->")?;
        self.comment("<!--".len() + body.len() + "-->".len());
        Ok(true)
    }

    /// Consume a valid UTF-8 prefix by byte count and update character coordinates. The count must
    /// end at a character boundary.
    pub fn advance(&mut self, bytes: usize) -> &'a str {
        let (prefix, rest) = self.rest.split_at(bytes);
        self.rest = rest;
        for c in prefix.chars() {
            if c == '\n' {
                self.at.line += 1;
                self.at.column = 1;
            } else {
                self.at.column += 1;
            }
        }
        prefix
    }

    /// Borrow the text preceding a required delimiter and advance past both. Report a missing
    /// delimiter at the current span.
    pub fn until(&mut self, delimiter: &str) -> Result<&'a str> {
        let n = self
            .rest
            .find(delimiter)
            .ok_or_else(|| self.at.error(format!("missing '{delimiter}'")))?;
        let text = self.advance(n);
        self.advance(delimiter.len());
        Ok(text)
    }

    /// Consume an exact prefix without skipping whitespace or moving on mismatch.
    pub fn take(&mut self, token: &str) -> bool {
        if self.rest.starts_with(token) {
            self.advance(token.len());
            return true;
        }
        false
    }

    /// Skip whitespace and, in controller mode, record and skip line comments.
    pub fn space(&mut self) {
        loop {
            self.advance(self.rest.len() - self.rest.trim_start().len());
            if !(self.controller && self.take("//")) {
                return;
            }
            let body = self.advance(self.rest.find('\n').unwrap_or(self.rest.len()));
            self.comment("//".len() + body.len());
        }
    }

    /// Skip whitespace before attempting to consume an optional token.
    pub fn eat(&mut self, token: &str) -> bool {
        self.space();
        self.take(token)
    }

    /// Require a token after whitespace or report its expected spelling.
    pub fn expect(&mut self, token: &str) -> Result<()> {
        self.eat(token)
            .then_some(())
            .ok_or_else(|| self.at.error(format!("expected '{token}'")))
    }

    /// Read an ASCII identifier, permitting colon and hyphen after the initial letter in markup
    /// mode.
    pub fn word(&mut self, html: bool) -> Result<String> {
        self.space();
        let n = self
            .rest
            .bytes()
            .take_while(|b| {
                b.is_ascii_alphanumeric() || *b == b'_' || (html && matches!(b, b':' | b'-'))
            })
            .count();
        if n == 0 || !self.rest.as_bytes()[0].is_ascii_alphabetic() {
            return Err(self.at.error("expected an identifier"));
        }
        Ok(self.advance(n).into())
    }

    /// Read double-quoted text and decode supported escapes. Reject literal line breaks and
    /// truncated escapes.
    pub fn string(&mut self) -> Result<String> {
        self.expect("\"")?;
        let mut value = String::new();
        loop {
            let n = self
                .rest
                .find(['"', '\\', '\n', '\r'])
                .ok_or_else(|| self.at.error("unterminated string"))?;
            value.push_str(self.advance(n));
            if self.take("\"") {
                return Ok(value);
            }
            if !self.take("\\") {
                return Err(self.at.error("use \\n to escape a line break"));
            }
            let c = self
                .rest
                .chars()
                .next()
                .ok_or_else(|| self.at.error("truncated escape"))?;
            value.push(match c {
                'n' => '\n',
                't' => '\t',
                'r' => '\r',
                '"' | '\\' => c,
                _ => return Err(self.at.error("invalid string escape")),
            });
            self.advance(c.len_utf8());
        }
    }

    /// Read a tag and unique attributes, returning the node and whether it closed itself.
    pub fn opening<T: Content>(&mut self) -> Result<(Markup<T>, bool)> {
        let at = self.at.clone();
        self.expect("<")?;
        let tag = self.word(true)?;
        let mut attrs = Vec::new();
        let mut names = BTreeSet::new();
        let empty = loop {
            if self.eat(">") {
                break false;
            }
            if self.eat("/>") {
                break true;
            }
            let attr = self.word(true)?;
            if !names.insert(attr.clone()) {
                return Err(self.at.error(format!("duplicate attribute '{attr}'")));
            }
            self.expect("=")?;
            self.space();
            let value = if self.rest.starts_with('"') {
                T::text(self.at.clone(), self.string()?)
            } else {
                T::substitution(self)?
            };
            attrs.push((attr, value));
        };
        Ok((
            Markup {
                at,
                end: self.at.clone(),
                preceded_by_space: false,
                tag,
                attrs,
                children: vec![],
            },
            empty,
        ))
    }

    /// Require a closing tag matching the expected parent name.
    pub fn close(&mut self, tag: &str) -> Result<()> {
        self.expect("</")?;
        let actual = self.word(true)?;
        if actual != tag {
            return Err(self
                .at
                .error(format!("expected </{tag}>, found </{actual}>")));
        }
        self.expect(">")
    }

    /// Parse the content of a parent at the supplied nesting depth.
    pub fn children<T: Content>(&mut self, parent: &str, depth: usize) -> Result<Vec<Markup<T>>> {
        self.child_list(parent, parent, depth)
    }

    /// Bound nesting and node count, preserve inline spacing and group a button’s all-text
    /// fragments into a single caption.
    fn child_list<T: Content>(
        &mut self,
        close: &str,
        parent: &str,
        depth: usize,
    ) -> Result<Vec<Markup<T>>> {
        if depth > MAX_DEPTH {
            return Err(self.at.error("markup nesting limit exceeded"));
        }
        let mut nodes = Vec::new();
        let mut between = false;
        while !self.rest.starts_with("</") {
            self.template_nodes += 1;
            if self.template_nodes > MAX_TEMPLATE_NODES {
                return Err(self.at.error("template node limit exceeded"));
            }
            if self.rest.is_empty() {
                return Err(self.at.error(format!("missing </{close}>")));
            }
            if self.html_comment()? {
                continue;
            }
            if self.rest.starts_with('<') {
                let (mut node, empty) = self.opening()?;
                node.preceded_by_space = std::mem::take(&mut between);
                if !empty {
                    // A named layout accepts only slot divs, so formatting
                    // spaces between those divs never create anonymous slots.
                    let context = if node.tag == "div" && node.get("layout").is_some() {
                        "layout"
                    } else {
                        &node.tag
                    };
                    node.children = self.child_list(&node.tag, context, depth + 1)?;
                    node.end = self.at.clone();
                }
                nodes.push(node);
            } else {
                let at = self.at.clone();
                let value = if self.rest.starts_with('{') {
                    T::substitution(self)?
                } else {
                    let n = self.rest.find(['<', '{', '}']).unwrap_or(self.rest.len());
                    if n == 0 {
                        return Err(self.at.error("unmatched '}'"));
                    }
                    let text = self.advance(n);
                    // Only HTML space characters collapse. A nonbreaking
                    // space, including one at a text boundary, is content.
                    let space = |c| matches!(c, ' ' | '\t' | '\n' | '\r' | '\x0c');
                    if text.trim_matches(space).is_empty() {
                        // Two substitutions can be separated inside any
                        // branch or fill before it expands into its parent.
                        let between_values = nodes.last().is_some_and(|n| n.tag == "#text")
                            && self.rest.starts_with('{');
                        let separator = !nodes.is_empty()
                            && !self.rest.starts_with("</")
                            && (matches!(parent, "span" | "h2" | "h3" | "label")
                                || (matches!(parent, "div" | "button") && !text.contains('\n')));
                        if !between_values && !separator {
                            // A line ending between children may be a space
                            // in inline flow. Preserve the boundary without a widget.
                            between = !nodes.is_empty() && matches!(parent, "div" | "button");
                            continue;
                        }
                    }
                    T::text(at.clone(), text.into())
                };
                nodes.push(Markup {
                    at,
                    end: self.at.clone(),
                    preceded_by_space: std::mem::take(&mut between),
                    tag: "#text".into(),
                    attrs: vec![("value".into(), value)],
                    children: vec![],
                });
            }
        }
        self.close(close)?;
        // A caption interpolates into one text widget, just like a span.
        // Buttons with explicit child elements keep their authored layout.
        if parent == "button" && nodes.len() > 1 && nodes.iter().all(|child| child.tag == "#text") {
            return Ok(vec![Markup {
                at: nodes[0].at.clone(),
                end: nodes.last().unwrap().end.clone(),
                preceded_by_space: false,
                tag: "span".into(),
                attrs: Vec::new(),
                children: nodes,
            }]);
        }
        Ok(nodes)
    }
}
/// Adapt markup parsing to either static text or compiled expression syntax.
pub trait Content: Sized {
    /// Construct literal content using its source position and decoded text.
    fn text(at: Span, value: String) -> Self;
    /// Read an embedded expression from the shared cursor or reject it for this content type.
    fn substitution(cursor: &mut Cursor<'_>) -> Result<Self>;
}
impl Content for String {
    /// Keep the literal string unchanged for a data-only layout.
    fn text(_: Span, value: String) -> Self {
        value
    }
    /// Reject substitutions because installed layout values must remain literal.
    fn substitution(cursor: &mut Cursor<'_>) -> Result<Self> {
        Err(cursor.at.error("layout values must be literal"))
    }
}
