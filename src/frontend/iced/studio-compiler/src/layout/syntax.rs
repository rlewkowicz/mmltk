//! Shared source positions and HTML lexer. The caller supplies the syntax
//! accepted at a substitution. Installed layouts accept literal values only.
use std::collections::BTreeSet;
use std::fmt;
use std::ops::Range;
use std::rc::Rc;

pub type Result<T> = std::result::Result<T, String>;

#[derive(Clone, Debug, Eq, PartialEq, Ord, PartialOrd)]
pub struct Span {
    pub file: Rc<str>,
    pub line: usize,
    pub column: usize,
}

impl Span {
    pub fn start(file: &str) -> Self {
        Self {
            file: file.into(),
            line: 1,
            column: 1,
        }
    }

    pub fn error(&self, message: impl fmt::Display) -> String {
        format!("{self}: {message}")
    }
}

impl fmt::Display for Span {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}:{}:{}", self.file, self.line, self.column)
    }
}

pub const MAX_DEPTH: usize = 64;
const MAX_TEMPLATE_NODES: usize = 16384;

#[derive(Clone, Debug)]
pub struct Markup<T> {
    pub at: Span,
    pub end: Span,
    pub preceded_by_space: bool,
    pub tag: String,
    pub attrs: Vec<(String, T)>,
    pub children: Vec<Self>,
}

impl<T> Markup<T> {
    pub fn get(&self, attr: &str) -> Option<&T> {
        self.attrs
            .iter()
            .find(|(name, _)| name == attr)
            .map(|(_, value)| value)
    }

    pub fn need(&self, attr: &str) -> Result<&T> {
        self.get(attr)
            .ok_or_else(|| self.at.error(format!("<{}> requires '{attr}'", self.tag)))
    }
}
pub fn identifier(name: &str) -> bool {
    let mut chars = name.bytes();
    chars.next().is_some_and(|b| b.is_ascii_alphabetic())
        && chars.all(|b| b.is_ascii_alphanumeric() || b == b'_')
}

pub struct Cursor<'a> {
    pub at: Span,
    pub rest: &'a str,
    comments: Option<(usize, &'a mut Vec<Range<usize>>)>,
    pub controller: bool,
    #[allow(dead_code)] // Used only for compiled substitutions.
    pub expr_parts: usize,
    template_nodes: usize,
}

impl<'a> Cursor<'a> {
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

    pub fn rest(&self) -> &'a str {
        self.rest
    }

    #[allow(dead_code)] // Compiler cleanup only.
    pub fn track_comments(mut self, ranges: &'a mut Vec<Range<usize>>) -> Self {
        self.comments = Some((self.rest.len(), ranges));
        self
    }

    fn comment(&mut self, bytes: usize) {
        if let Some((size, ranges)) = &mut self.comments {
            let end = *size - self.rest.len();
            ranges.push(end - bytes..end);
        }
    }

    pub fn html_comment(&mut self) -> Result<bool> {
        if !self.take("<!--") {
            return Ok(false);
        }
        let body = self.until("-->")?;
        self.comment("<!--".len() + body.len() + "-->".len());
        Ok(true)
    }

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

    pub fn until(&mut self, delimiter: &str) -> Result<&'a str> {
        let n = self
            .rest
            .find(delimiter)
            .ok_or_else(|| self.at.error(format!("missing '{delimiter}'")))?;
        let text = self.advance(n);
        self.advance(delimiter.len());
        Ok(text)
    }

    pub fn take(&mut self, token: &str) -> bool {
        if self.rest.starts_with(token) {
            self.advance(token.len());
            return true;
        }
        false
    }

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

    pub fn eat(&mut self, token: &str) -> bool {
        self.space();
        self.take(token)
    }

    pub fn expect(&mut self, token: &str) -> Result<()> {
        self.eat(token)
            .then_some(())
            .ok_or_else(|| self.at.error(format!("expected '{token}'")))
    }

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

    pub fn children<T: Content>(&mut self, parent: &str, depth: usize) -> Result<Vec<Markup<T>>> {
        self.child_list(parent, parent, depth)
    }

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
pub trait Content: Sized {
    fn text(at: Span, value: String) -> Self;
    fn substitution(cursor: &mut Cursor<'_>) -> Result<Self>;
}
impl Content for String {
    fn text(_: Span, value: String) -> Self {
        value
    }
    fn substitution(cursor: &mut Cursor<'_>) -> Result<Self> {
        Err(cursor.at.error("layout values must be literal"))
    }
}
