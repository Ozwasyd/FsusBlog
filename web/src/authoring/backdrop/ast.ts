/**
 * Pure zero-dependency mathematical expression AST parser & evaluator.
 * Strictly forbids eval() and new Function(); bounded node count & depth.
 */

export type ExprErrorCode =
  | 'SYNTAX_ERROR'
  | 'UNKNOWN_IDENT'
  | 'UNKNOWN_FUNC'
  | 'BAD_ARITY'
  | 'EXPR_TOO_COMPLEX'
  | 'DIV_BY_ZERO'
  | 'NON_FINITE_VALUE'

export class ExprError extends Error {
  readonly code: ExprErrorCode
  readonly column: number

  constructor(code: ExprErrorCode, message: string, column = 0) {
    super(message)
    this.name = 'ExprError'
    this.code = code
    this.column = column
  }
}

export interface EvalEnv {
  readonly t: number
  readonly s: number
  readonly i: number
  readonly n: number
  readonly u: number
  readonly v: number
  readonly sx: (t: number) => number
  readonly sy: (t: number) => number
  readonly tx: (t: number) => number
  readonly ty: (t: number) => number
  readonly nx: (t: number) => number
  readonly ny: (t: number) => number
  readonly ax: (k: number) => number
  readonly ay: (k: number) => number
}

type TokenKind =
  | 'num' | 'ident' | 'op' | 'lparen' | 'rparen' | 'comma' | 'question' | 'colon' | 'eof'

interface Token {
  readonly kind: TokenKind
  readonly text: string
  readonly num: number
  readonly col: number
}

type AstNode =
  | { readonly kind: 'num'; readonly value: number; readonly col: number }
  | { readonly kind: 'ident'; readonly name: string; readonly col: number }
  | { readonly kind: 'unary'; readonly op: '+' | '-' | '!'; readonly arg: AstNode; readonly col: number }
  | {
      readonly kind: 'binary'
      readonly op: '+' | '-' | '*' | '/' | '%' | '^' | '<' | '<=' | '>' | '>=' | '==' | '!=' | '&&' | '||'
      readonly left: AstNode
      readonly right: AstNode
      readonly col: number
    }
  | { readonly kind: 'ternary'; readonly cond: AstNode; readonly thenBranch: AstNode; readonly elseBranch: AstNode; readonly col: number }
  | { readonly kind: 'call'; readonly name: string; readonly args: readonly AstNode[]; readonly col: number }

const MAX_EXPR_LENGTH = 2048
const MAX_AST_NODES = 256
const MAX_AST_DEPTH = 32

const CONSTANTS: Readonly<Record<string, number>> = {
  PI: Math.PI,
  pi: Math.PI,
  TAU: Math.PI * 2,
  tau: Math.PI * 2,
  E: Math.E,
  e: Math.E,
  PHI: (1 + Math.sqrt(5)) * 0.5,
  phi: (1 + Math.sqrt(5)) * 0.5,
}

const KNOWN_VARS = new Set(['t', 's', 'i', 'n', 'u', 'v'])

const FUNC_ARITY: Readonly<Record<string, readonly [number, number]>> = {
  sin: [1, 1], cos: [1, 1], tan: [1, 1],
  asin: [1, 1], acos: [1, 1], atan: [1, 1], atan2: [2, 2],
  sinh: [1, 1], cosh: [1, 1], tanh: [1, 1],
  exp: [1, 1], log: [1, 1], log2: [1, 1], log10: [1, 1],
  sqrt: [1, 1], cbrt: [1, 1], pow: [2, 2], hypot: [2, 2],
  abs: [1, 1], sign: [1, 1], floor: [1, 1], ceil: [1, 1], round: [1, 1], fract: [1, 1],
  mod: [2, 2], min: [2, 4], max: [2, 4], clamp: [3, 3], lerp: [3, 3],
  step: [2, 2], smoothstep: [3, 3], smootherstep: [3, 3],
  noise2d: [2, 2], fbm2d: [2, 3],
  sx: [1, 1], sy: [1, 1], tx: [1, 1], ty: [1, 1], nx: [1, 1], ny: [1, 1],
  ax: [1, 1], ay: [1, 1],
}

// Deterministic 2D gradient noise (Perlin-style with integer avalanche hash, zero external deps).
const GRAD_X = [1, -1, 1, -1, 1, -1, 0, 0]
const GRAD_Y = [1, 1, -1, -1, 0, 0, 1, -1]

function hash2i(ix: number, iy: number): number {
  let h = (Math.imul(ix | 0, 374761393) + Math.imul(iy | 0, 668265263)) | 0
  h = Math.imul(h ^ (h >>> 13), 1274126177) | 0
  return (h ^ (h >>> 16)) & 7
}

function fadeQuintic(t: number): number {
  return t * t * t * (t * (t * 6 - 15) + 10)
}

export function noise2d(x: number, y: number): number {
  const ix = Math.floor(x)
  const iy = Math.floor(y)
  const fx = x - ix
  const fy = y - iy
  const u = fadeQuintic(fx)
  const v = fadeQuintic(fy)

  const g00 = hash2i(ix, iy)
  const g10 = hash2i(ix + 1, iy)
  const g01 = hash2i(ix, iy + 1)
  const g11 = hash2i(ix + 1, iy + 1)

  const n00 = GRAD_X[g00] * fx + GRAD_Y[g00] * fy
  const n10 = GRAD_X[g10] * (fx - 1) + GRAD_Y[g10] * fy
  const n01 = GRAD_X[g01] * fx + GRAD_Y[g01] * (fy - 1)
  const n11 = GRAD_X[g11] * (fx - 1) + GRAD_Y[g11] * (fy - 1)

  const nx0 = n00 + u * (n10 - n00)
  const nx1 = n01 + u * (n11 - n01)
  return nx0 + v * (nx1 - nx0)
}

export function fbm2d(x: number, y: number, octaves = 3): number {
  const count = Math.max(1, Math.min(6, Math.round(octaves)))
  let sum = 0
  let amp = 0.5
  let freq = 1
  let norm = 0
  for (let o = 0; o < count; o++) {
    sum += amp * noise2d(x * freq, y * freq)
    norm += amp
    amp *= 0.5
    freq *= 2.02
  }
  return norm > 0 ? sum / norm : 0
}

function tokenize(source: string): Token[] {
  if (source.length > MAX_EXPR_LENGTH) {
    throw new ExprError('EXPR_TOO_COMPLEX', `Expression exceeds ${MAX_EXPR_LENGTH} characters.`, 0)
  }
  const tokens: Token[] = []
  let i = 0
  const n = source.length
  while (i < n) {
    const ch = source.charCodeAt(i)
    if (ch === 32 || ch === 9 || ch === 10 || ch === 13) { i++; continue }
    const col = i

    // Number literal
    if ((ch >= 48 && ch <= 57) || (ch === 46 && i + 1 < n && source.charCodeAt(i + 1) >= 48 && source.charCodeAt(i + 1) <= 57)) {
      let j = i
      let hasDot = false
      while (j < n) {
        const c = source.charCodeAt(j)
        if (c >= 48 && c <= 57) { j++; continue }
        if (c === 46 && !hasDot) { hasDot = true; j++; continue }
        break
      }
      if (j < n && (source[j] === 'e' || source[j] === 'E')) {
        let k = j + 1
        if (k < n && (source[k] === '+' || source[k] === '-')) k++
        const expStart = k
        while (k < n && source.charCodeAt(k) >= 48 && source.charCodeAt(k) <= 57) k++
        if (k === expStart) throw new ExprError('SYNTAX_ERROR', 'Invalid exponent in number literal.', col)
        j = k
      }
      const text = source.slice(i, j)
      const num = Number(text)
      if (!Number.isFinite(num)) throw new ExprError('NON_FINITE_VALUE', `Number literal "${text}" is not finite.`, col)
      tokens.push({ kind: 'num', text, num, col })
      i = j
      continue
    }

    // Identifier
    if ((ch >= 65 && ch <= 90) || (ch >= 97 && ch <= 122) || ch === 95) {
      let j = i + 1
      while (j < n) {
        const c = source.charCodeAt(j)
        if ((c >= 65 && c <= 90) || (c >= 97 && c <= 122) || (c >= 48 && c <= 57) || c === 95) j++
        else break
      }
      tokens.push({ kind: 'ident', text: source.slice(i, j), num: 0, col })
      i = j
      continue
    }

    const two = source.slice(i, i + 2)
    if (two === '<=' || two === '>=' || two === '==' || two === '!=' || two === '&&' || two === '||') {
      tokens.push({ kind: 'op', text: two, num: 0, col })
      i += 2
      continue
    }

    const c = source[i]
    if (c === '(') { tokens.push({ kind: 'lparen', text: c, num: 0, col }); i++; continue }
    if (c === ')') { tokens.push({ kind: 'rparen', text: c, num: 0, col }); i++; continue }
    if (c === ',') { tokens.push({ kind: 'comma', text: c, num: 0, col }); i++; continue }
    if (c === '?') { tokens.push({ kind: 'question', text: c, num: 0, col }); i++; continue }
    if (c === ':') { tokens.push({ kind: 'colon', text: c, num: 0, col }); i++; continue }
    if (c === '+' || c === '-' || c === '*' || c === '/' || c === '%' || c === '^' || c === '<' || c === '>' || c === '!') {
      tokens.push({ kind: 'op', text: c, num: 0, col })
      i++
      continue
    }

    throw new ExprError('SYNTAX_ERROR', `Unexpected character "${c}".`, col)
  }
  tokens.push({ kind: 'eof', text: '', num: 0, col: n })
  return tokens
}

export class CompiledExpr {
  readonly source: string
  private readonly root: AstNode

  constructor(source: string, root: AstNode) {
    this.source = source
    this.root = root
  }

  evaluate(env: EvalEnv): number {
    const val = evalNode(this.root, env)
    if (!Number.isFinite(val)) {
      throw new ExprError('NON_FINITE_VALUE', 'Expression evaluated to NaN or Infinity.', this.root.col)
    }
    return val
  }
}

export function compileExpression(source: string): CompiledExpr {
  const trimmed = source.trim()
  if (!trimmed) {
    throw new ExprError('SYNTAX_ERROR', 'Expression cannot be empty.', 0)
  }
  const tokens = tokenize(trimmed)
  let pos = 0
  let nodeCount = 0

  const track = <T extends AstNode>(node: T): T => {
    nodeCount++
    if (nodeCount > MAX_AST_NODES) {
      throw new ExprError('EXPR_TOO_COMPLEX', `Expression exceeds ${MAX_AST_NODES} AST nodes.`, node.col)
    }
    return node
  }

  const peek = () => tokens[pos]
  const next = () => tokens[pos++]

  function parseTernary(depth: number): AstNode {
    if (depth > MAX_AST_DEPTH) throw new ExprError('EXPR_TOO_COMPLEX', 'Expression nesting depth exceeded.', peek().col)
    const cond = parseOr(depth + 1)
    if (peek().kind === 'question') {
      const q = next()
      const thenBranch = parseTernary(depth + 1)
      if (peek().kind !== 'colon') {
        throw new ExprError('SYNTAX_ERROR', 'Expected ":" in ternary expression.', peek().col)
      }
      next()
      const elseBranch = parseTernary(depth + 1)
      return track({ kind: 'ternary', cond, thenBranch, elseBranch, col: q.col })
    }
    return cond
  }

  function parseOr(depth: number): AstNode {
    let left = parseAnd(depth)
    while (peek().kind === 'op' && peek().text === '||') {
      const op = next()
      left = track({ kind: 'binary', op: '||', left, right: parseAnd(depth), col: op.col })
    }
    return left
  }

  function parseAnd(depth: number): AstNode {
    let left = parseEquality(depth)
    while (peek().kind === 'op' && peek().text === '&&') {
      const op = next()
      left = track({ kind: 'binary', op: '&&', left, right: parseEquality(depth), col: op.col })
    }
    return left
  }

  function parseEquality(depth: number): AstNode {
    let left = parseRelational(depth)
    while (peek().kind === 'op' && (peek().text === '==' || peek().text === '!=')) {
      const op = next()
      left = track({ kind: 'binary', op: op.text as '==' | '!=', left, right: parseRelational(depth), col: op.col })
    }
    return left
  }

  function parseRelational(depth: number): AstNode {
    let left = parseAdditive(depth)
    while (peek().kind === 'op' && (peek().text === '<' || peek().text === '<=' || peek().text === '>' || peek().text === '>=')) {
      const op = next()
      left = track({ kind: 'binary', op: op.text as '<' | '<=' | '>' | '>=', left, right: parseAdditive(depth), col: op.col })
    }
    return left
  }

  function parseAdditive(depth: number): AstNode {
    let left = parseMultiplicative(depth)
    while (peek().kind === 'op' && (peek().text === '+' || peek().text === '-')) {
      const op = next()
      left = track({ kind: 'binary', op: op.text as '+' | '-', left, right: parseMultiplicative(depth), col: op.col })
    }
    return left
  }

  function parseMultiplicative(depth: number): AstNode {
    let left = parseUnary(depth)
    while (peek().kind === 'op' && (peek().text === '*' || peek().text === '/' || peek().text === '%')) {
      const op = next()
      left = track({ kind: 'binary', op: op.text as '*' | '/' | '%', left, right: parseUnary(depth), col: op.col })
    }
    return left
  }

  function parseUnary(depth: number): AstNode {
    if (peek().kind === 'op' && (peek().text === '+' || peek().text === '-' || peek().text === '!')) {
      const op = next()
      return track({ kind: 'unary', op: op.text as '+' | '-' | '!', arg: parseUnary(depth + 1), col: op.col })
    }
    return parsePower(depth)
  }

  function parsePower(depth: number): AstNode {
    const base = parsePrimary(depth)
    if (peek().kind === 'op' && peek().text === '^') {
      const op = next()
      return track({ kind: 'binary', op: '^', left: base, right: parseUnary(depth + 1), col: op.col })
    }
    return base
  }

  function parsePrimary(depth: number): AstNode {
    if (depth > MAX_AST_DEPTH) throw new ExprError('EXPR_TOO_COMPLEX', 'Expression nesting depth exceeded.', peek().col)
    const tok = peek()
    if (tok.kind === 'num') {
      next()
      return track({ kind: 'num', value: tok.num, col: tok.col })
    }
    if (tok.kind === 'ident') {
      next()
      if (peek().kind === 'lparen') {
        next()
        const args: AstNode[] = []
        if (peek().kind !== 'rparen') {
          args.push(parseTernary(depth + 1))
          while (peek().kind === 'comma') {
            next()
            args.push(parseTernary(depth + 1))
          }
        }
        if (peek().kind !== 'rparen') {
          throw new ExprError('SYNTAX_ERROR', `Expected ")" after arguments to "${tok.text}".`, peek().col)
        }
        next()
        const arity = FUNC_ARITY[tok.text]
        if (!arity) {
          throw new ExprError('UNKNOWN_FUNC', `Unknown function "${tok.text}".`, tok.col)
        }
        if (args.length < arity[0] || args.length > arity[1]) {
          throw new ExprError(
            'BAD_ARITY',
            `Function "${tok.text}" expects ${arity[0] === arity[1] ? arity[0] : `${arity[0]}..${arity[1]}`} arguments, got ${args.length}.`,
            tok.col,
          )
        }
        return track({ kind: 'call', name: tok.text, args, col: tok.col })
      }
      if (tok.text in CONSTANTS) {
        return track({ kind: 'num', value: CONSTANTS[tok.text], col: tok.col })
      }
      if (!KNOWN_VARS.has(tok.text)) {
        throw new ExprError('UNKNOWN_IDENT', `Unknown variable "${tok.text}".`, tok.col)
      }
      return track({ kind: 'ident', name: tok.text, col: tok.col })
    }
    if (tok.kind === 'lparen') {
      next()
      const expr = parseTernary(depth + 1)
      if (peek().kind !== 'rparen') {
        throw new ExprError('SYNTAX_ERROR', 'Missing closing ")".', peek().col)
      }
      next()
      return expr
    }
    throw new ExprError('SYNTAX_ERROR', tok.kind === 'eof' ? 'Unexpected end of expression.' : `Unexpected token "${tok.text}".`, tok.col)
  }

  const root = parseTernary(0)
  if (peek().kind !== 'eof') {
    throw new ExprError('SYNTAX_ERROR', `Unexpected trailing token "${peek().text}".`, peek().col)
  }
  return new CompiledExpr(trimmed, root)
}

function checkFinite(value: number, col: number, msg = 'Non-finite math result.'): number {
  if (!Number.isFinite(value)) throw new ExprError('NON_FINITE_VALUE', msg, col)
  return value
}

function evalNode(node: AstNode, env: EvalEnv): number {
  switch (node.kind) {
    case 'num':
      return node.value
    case 'ident':
      switch (node.name) {
        case 't': return env.t
        case 's': return env.s
        case 'i': return env.i
        case 'n': return env.n
        case 'u': return env.u
        case 'v': return env.v
        default: throw new ExprError('UNKNOWN_IDENT', `Unknown variable "${node.name}".`, node.col)
      }
    case 'unary': {
      const a = evalNode(node.arg, env)
      if (node.op === '+') return a
      if (node.op === '-') return -a
      return a === 0 ? 1 : 0
    }
    case 'ternary':
      return evalNode(node.cond, env) !== 0 ? evalNode(node.thenBranch, env) : evalNode(node.elseBranch, env)
    case 'binary': {
      if (node.op === '&&') return evalNode(node.left, env) !== 0 && evalNode(node.right, env) !== 0 ? 1 : 0
      if (node.op === '||') return evalNode(node.left, env) !== 0 || evalNode(node.right, env) !== 0 ? 1 : 0
      const l = evalNode(node.left, env)
      const r = evalNode(node.right, env)
      switch (node.op) {
        case '+': return checkFinite(l + r, node.col)
        case '-': return checkFinite(l - r, node.col)
        case '*': return checkFinite(l * r, node.col)
        case '/':
          if (r === 0) throw new ExprError('DIV_BY_ZERO', 'Division by zero.', node.col)
          return checkFinite(l / r, node.col)
        case '%':
          if (r === 0) throw new ExprError('DIV_BY_ZERO', 'Modulo by zero.', node.col)
          return checkFinite(l % r, node.col)
        case '^': return checkFinite(Math.pow(l, r), node.col, 'Invalid exponentiation.')
        case '<': return l < r ? 1 : 0
        case '<=': return l <= r ? 1 : 0
        case '>': return l > r ? 1 : 0
        case '>=': return l >= r ? 1 : 0
        case '==': return l === r ? 1 : 0
        case '!=': return l !== r ? 1 : 0
      }
    }
    case 'call': {
      const a = node.args.map(arg => evalNode(arg, env))
      switch (node.name) {
        case 'sin': return Math.sin(a[0])
        case 'cos': return Math.cos(a[0])
        case 'tan': return checkFinite(Math.tan(a[0]), node.col)
        case 'asin': return checkFinite(Math.asin(a[0]), node.col, 'asin domain error.')
        case 'acos': return checkFinite(Math.acos(a[0]), node.col, 'acos domain error.')
        case 'atan': return Math.atan(a[0])
        case 'atan2': return Math.atan2(a[0], a[1])
        case 'sinh': return checkFinite(Math.sinh(a[0]), node.col)
        case 'cosh': return checkFinite(Math.cosh(a[0]), node.col)
        case 'tanh': return Math.tanh(a[0])
        case 'exp': return checkFinite(Math.exp(a[0]), node.col)
        case 'log': return checkFinite(Math.log(a[0]), node.col, 'log domain error.')
        case 'log2': return checkFinite(Math.log2(a[0]), node.col, 'log2 domain error.')
        case 'log10': return checkFinite(Math.log10(a[0]), node.col, 'log10 domain error.')
        case 'sqrt': return checkFinite(Math.sqrt(a[0]), node.col, 'sqrt domain error.')
        case 'cbrt': return Math.cbrt(a[0])
        case 'pow': return checkFinite(Math.pow(a[0], a[1]), node.col, 'pow domain error.')
        case 'hypot': return checkFinite(Math.hypot(a[0], a[1]), node.col)
        case 'abs': return Math.abs(a[0])
        case 'sign': return Math.sign(a[0])
        case 'floor': return Math.floor(a[0])
        case 'ceil': return Math.ceil(a[0])
        case 'round': return Math.round(a[0])
        case 'fract': return a[0] - Math.floor(a[0])
        case 'mod':
          if (a[1] === 0) throw new ExprError('DIV_BY_ZERO', 'mod() divisor is zero.', node.col)
          return checkFinite(((a[0] % a[1]) + a[1]) % a[1], node.col)
        case 'min': return Math.min(...a)
        case 'max': return Math.max(...a)
        case 'clamp': {
          const lo = Math.min(a[1], a[2])
          const hi = Math.max(a[1], a[2])
          return Math.max(lo, Math.min(hi, a[0]))
        }
        case 'lerp': return checkFinite(a[0] + (a[1] - a[0]) * a[2], node.col)
        case 'step': return a[1] < a[0] ? 0 : 1
        case 'smoothstep': {
          if (a[0] === a[1]) throw new ExprError('DIV_BY_ZERO', 'smoothstep edges cannot be equal.', node.col)
          const r = Math.max(0, Math.min(1, (a[2] - a[0]) / (a[1] - a[0])))
          return r * r * (3 - 2 * r)
        }
        case 'smootherstep': {
          if (a[0] === a[1]) throw new ExprError('DIV_BY_ZERO', 'smootherstep edges cannot be equal.', node.col)
          const r = Math.max(0, Math.min(1, (a[2] - a[0]) / (a[1] - a[0])))
          return r * r * r * (r * (r * 6 - 15) + 10)
        }
        case 'noise2d': return noise2d(a[0], a[1])
        case 'fbm2d': return fbm2d(a[0], a[1], a.length >= 3 ? a[2] : 3)
        case 'sx': return env.sx(a[0])
        case 'sy': return env.sy(a[0])
        case 'tx': return env.tx(a[0])
        case 'ty': return env.ty(a[0])
        case 'nx': return env.nx(a[0])
        case 'ny': return env.ny(a[0])
        case 'ax': return env.ax(a[0])
        case 'ay': return env.ay(a[0])
        default: throw new ExprError('UNKNOWN_FUNC', `Unknown function "${node.name}".`, node.col)
      }
    }
  }
}
