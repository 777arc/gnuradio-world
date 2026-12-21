export function fieldIssue(
  issues: readonly { uid: string; field: string; message: string }[], uid: string, field: string,
): string {
  return issues.find(issue => issue.uid === uid && issue.field === field)?.message || '';
}

/** An error wins over a warning; a warning leaves the field itself valid. */
export function setFieldError(
  node: HTMLElement, errorNode: HTMLElement, message: string, warning = '',
): void {
  const shown = message || warning;
  node.classList.toggle('field-invalid', !!message);
  node.setAttribute('aria-invalid', String(!!message));
  if (shown) node.setAttribute('title', shown);
  else node.removeAttribute('title');
  errorNode.classList.toggle('field-warning', !message && !!warning);
  errorNode.textContent = shown;
  errorNode.hidden = !shown;
}
