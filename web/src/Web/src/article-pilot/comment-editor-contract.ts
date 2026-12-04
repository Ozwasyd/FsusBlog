import type { CommentNode } from '../../../Contracts/comment-read'
import type { ArticleCoordinate } from '../visible-article-read'

export type EditorIntent =
  | { kind: 'write' }
  | { kind: 'anonymous' }
  | { kind: 'reply' | 'edit' | 'delete' | 'report'; node: CommentNode }

export type EditorOptions = ArticleCoordinate & {
  signal: AbortSignal
  writeEnabled: boolean
  onChange: (notice: string, commentId?: string) => void
}

export interface MountedEditor {
  open(intent: EditorIntent, focus: boolean): void
  clearReply(): void
  setWriteEnabled(value: boolean): void
  dispose(): void
}
