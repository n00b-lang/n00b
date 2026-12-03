;; -*- lexical-binding: t; -*-

(require 'rx)
(require 'seq)
(require 'subr-x)
(require 'n00b-mode-grammar)

(rx-define n00b-ident (seq (any alpha "_") (* (any alnum "_"))))
(rx-define n00b-word (word) (seq word symbol-end (+ blank)))
(rx-define n00b-punct (text) (seq text (* blank)))

(defvar n00b-program "n00b")
(defvar n00b-indent-offset 4)
(defvar n00b-format-on-save t)
(defvar n00b-flymake-enabled t)

(autoload 'n00b-format-buffer "n00b-format" nil t)
(autoload 'n00b-format-before-save "n00b-format")
(autoload 'n00b-flymake-backend "n00b-flymake")

(defconst n00b-mode--fence-syntax '((comment . "!") (string . "|")))

(defun n00b-mode--rx (form)
  (rx-to-string form t))

(defun n00b-mode--fence-open-regexp (fence)
  (concat (regexp-quote (plist-get fence :open))
          "\\(" (regexp-quote (plist-get fence :fill)) "+\\)"
          (if (plist-get fence :pad) "[ \t\n]" "")))

(defconst n00b-mode--opener-regexp
  (string-join
   (append (and n00b-mode--char-literal
                (list (n00b-mode--rx n00b-mode--char-literal)))
           (mapcar (lambda (fence)
                     (concat "\\(?:" (n00b-mode--fence-open-regexp fence) "\\)"))
                   n00b-mode--fences))
   "\\|"))

(defun n00b-mode--put-syntax (pos syntax)
  (put-text-property pos (1+ pos) 'syntax-table (string-to-syntax syntax)))

(defun n00b-mode--fence-at (pos)
  (save-excursion
    (goto-char pos)
    (catch 'found
      (dolist (fence n00b-mode--fences)
        (when (looking-at (n00b-mode--fence-open-regexp fence))
          (throw 'found (list fence (match-end 0)
                              (- (match-end 1) (match-beginning 1))))))
      nil)))

(defun n00b-mode--fence-syntax (fence)
  (alist-get (plist-get fence :syntax) n00b-mode--fence-syntax))

(defun n00b-mode--close-fence (opener from)
  (pcase-let* ((`(,fence ,opener-end ,count) opener)
               (pad (plist-get fence :pad))
               (closer (concat (if pad "[ \t\n]" "")
                               (regexp-quote
                                (apply #'concat
                                       (make-list count (plist-get fence :fill))))
                               (regexp-quote (plist-get fence :close)))))
    (goto-char (if pad (max (1- from) (1- opener-end)) (max from opener-end)))
    (if (re-search-forward closer nil t)
        (n00b-mode--put-syntax (1- (point)) (n00b-mode--fence-syntax fence))
      (goto-char (point-max)))))

(defun n00b-mode--syntax-propertize (start end)
  (goto-char start)
  (let* ((ppss (syntax-ppss start))
         (inside (nth 8 ppss)))
    (when (and inside
               (or (eq (nth 3 ppss) t) (eq (nth 7 ppss) 'syntax-table)))
      (when-let* ((opener (n00b-mode--fence-at inside)))
        (n00b-mode--close-fence opener start))))
  (while (and (< (point) end)
              (re-search-forward n00b-mode--opener-regexp end t))
    (let ((beg (match-beginning 0))
          (stop (match-end 0)))
      (unless (nth 8 (save-excursion (syntax-ppss beg)))
        (if-let* ((opener (n00b-mode--fence-at beg)))
            (progn
              (n00b-mode--put-syntax beg (n00b-mode--fence-syntax (car opener)))
              (n00b-mode--close-fence opener (nth 1 opener)))
          (n00b-mode--put-syntax beg "\"")
          (n00b-mode--put-syntax (1- stop) "\"")
          (goto-char stop))))))

(defvar n00b-mode-syntax-table
  (let ((table (make-syntax-table)))
    (mapc (lambda (c) (modify-syntax-entry c "." table)) n00b-mode--punctuation)
    (modify-syntax-entry ?_ "_" table)
    (dolist (pair (append n00b-mode--brackets n00b-mode--braces))
      (modify-syntax-entry (aref pair 0) (string ?\( (aref pair 1)) table)
      (modify-syntax-entry (aref pair 1) (string ?\) (aref pair 0)) table))
    (dolist (spec n00b-mode--strings)
      (let ((delimiter (aref (plist-get spec :quote) 0)))
        (if (plist-get spec :scalar)
            (modify-syntax-entry delimiter "." table)
          (modify-syntax-entry delimiter "\"" table)
          (modify-syntax-entry (aref (plist-get spec :escape) 0) "\\" table))))
    (dolist (comment n00b-mode--line-comments)
      (if (= (length comment) 1)
          (modify-syntax-entry (aref comment 0) "<" table)
        (if (eq (aref comment 0) (aref comment 1))
            (modify-syntax-entry (aref comment 0) ". 12" table)
          (modify-syntax-entry (aref comment 0) ". 1" table)
          (modify-syntax-entry (aref comment 1) ". 2" table))))
    (modify-syntax-entry ?\n ">" table)
    table))

(defun n00b-mode--definition-regexp (form)
  (n00b-mode--rx `(seq bol (* blank) ,form (group n00b-ident) symbol-end)))

(defconst n00b-mode--font-lock-keywords
  (append
   (mapcar (lambda (definition)
             (list (n00b-mode--definition-regexp (nth 1 definition)) 1
                   (if (equal (car definition) "Function")
                       'font-lock-function-name-face
                     'font-lock-type-face)))
           n00b-mode--definitions)
   `((,(regexp-opt n00b-mode--constants 'symbols) . font-lock-constant-face)
     (,(regexp-opt n00b-mode--keywords 'symbols) . font-lock-keyword-face)
     (,(concat "\\(?:^\\|[^.]\\)"
               (regexp-opt n00b-mode--soft-keywords 'symbols)
               "[ \t]+[[:alpha:]_'\"([]")
      1 font-lock-keyword-face)
     (,(n00b-mode--rx '(seq "'" n00b-ident)) . font-lock-type-face)
     (,(n00b-mode--rx '(seq "->" (* blank) (group n00b-ident)))
      1 font-lock-type-face)
     (,(n00b-mode--rx '(seq n00b-ident (* blank) ":" (* blank)
                            (group n00b-ident)))
      1 font-lock-type-face))))

(defun n00b-mode--code-end ()
  (save-excursion
    (end-of-line)
    (let ((ppss (syntax-ppss)))
      (when (nth 4 ppss)
        (goto-char (nth 8 ppss))))
    (skip-chars-backward " \t")
    (point)))

(defun n00b-mode--previous-code-line ()
  (let (found)
    (while (and (not found) (zerop (forward-line -1)))
      (back-to-indentation)
      (setq found (and (not (nth 8 (syntax-ppss)))
                       (< (point) (n00b-mode--code-end)))))
    found))

(defun n00b-mode--continuation-open-p (char)
  (seq-some (lambda (pair) (eq char (aref pair 0))) n00b-mode--brackets))

(defun n00b-mode--continues-p (pos)
  (save-excursion
    (goto-char pos)
    (let ((bol (line-beginning-position)))
      (and (> pos bol)
           (not (nth 8 (syntax-ppss (1- pos))))
           (seq-some
            (lambda (token)
              (let ((start (- pos (length token))))
                (and (>= start bol)
                     (string= token (buffer-substring-no-properties start pos))
                     (or (not (string-match-p "\\`\\(?:\\sw\\|\\s_\\)" token))
                         (= start bol)
                         (not (memq (char-syntax (char-before start)) '(?w ?_)))))))
            n00b-mode--continuers)))))

(defun n00b-mode--leads-p ()
  (save-excursion
    (back-to-indentation)
    (and (not (nth 8 (syntax-ppss)))
         (not (save-excursion (forward-comment 1)))
         (seq-some
          (lambda (token)
            (and (looking-at (regexp-quote token))
                 (or (not (string-match-p "\\(?:\\sw\\|\\s_\\)\\'" token))
                     (not (memq (char-syntax (or (char-after (match-end 0)) ?\s))
                                '(?w ?_))))))
          n00b-mode--leaders))))

(defun n00b-mode--continued-line-p ()
  (and (save-excursion (n00b-mode--previous-code-line))
       (or (n00b-mode--leads-p)
           (save-excursion
             (n00b-mode--previous-code-line)
             (n00b-mode--continues-p (n00b-mode--code-end))))))

(defun n00b-mode--statement-indentation ()
  (save-excursion
    (while (progn
             (beginning-of-line)
             (let* ((ppss (syntax-ppss))
                    (open (nth 1 ppss)))
               (cond ((nth 8 ppss) (goto-char (nth 8 ppss)) t)
                     ((and open (n00b-mode--continuation-open-p (char-after open)))
                      (goto-char open)
                      t)
                     ((n00b-mode--continued-line-p)
                      (n00b-mode--previous-code-line))))))
    (current-indentation)))

(defun n00b-mode--opens-block-p (pos)
  (and (> pos (point-min))
       (member (char-to-string (char-before pos)) n00b-mode--block-openers)
       (not (nth 8 (syntax-ppss (1- pos))))))

(defun n00b-mode--calculate-indentation ()
  (save-excursion
    (beginning-of-line)
    (let* ((ppss (syntax-ppss))
           (open (nth 1 ppss)))
      (cond
       ((nth 8 ppss) nil)
       ((and open (save-excursion (back-to-indentation) (looking-at-p "\\s)")))
        (goto-char open)
        (list (if (n00b-mode--continuation-open-p (char-after open))
                  (current-indentation)
                (n00b-mode--statement-indentation))
              'fixed))
       ((and open (n00b-mode--continuation-open-p (char-after open)))
        (goto-char open)
        (let ((base (current-indentation)))
          (goto-char (1+ open))
          (skip-chars-forward " \t")
          (list (if (< (point) (n00b-mode--code-end))
                    (current-column)
                  (+ base n00b-indent-offset))
                'continuation base)))
       (t
        (let ((floor (if open
                         (save-excursion
                           (goto-char open)
                           (+ (n00b-mode--statement-indentation) n00b-indent-offset))
                       0)))
          (if (not (save-excursion (n00b-mode--previous-code-line)))
              (list floor 'fixed)
            (let* ((leads (n00b-mode--leads-p))
                   (end (progn (n00b-mode--previous-code-line) (n00b-mode--code-end)))
                   (indent (n00b-mode--statement-indentation)))
              (cond ((n00b-mode--opens-block-p end)
                     (list (+ indent n00b-indent-offset) 'fixed))
                    ((or leads (n00b-mode--continues-p end))
                     (list (+ indent n00b-indent-offset) 'continuation indent))
                    (t (list (max indent floor) 'offside floor)))))))))))

(defun n00b-indent-line ()
  (interactive)
  (let ((target (n00b-mode--calculate-indentation)))
    (if (null target)
        'noindent
      (pcase-let* ((`(,indent ,kind ,bound) target)
                   (current (current-indentation))
                   (tab (memq this-command '(indent-for-tab-command n00b-indent-line)))
                   (again (and tab (eq this-command last-command)))
                   (blank (save-excursion (back-to-indentation) (eolp))))
        (pcase kind
          ('offside
           (cond (again
                  (when (> current bound)
                    (setq indent (max bound (- current n00b-indent-offset)))))
                 ((and (not tab) (not blank))
                  (setq indent (max current bound)))))
          ('continuation
           (cond (again
                  (when (= current indent)
                    (setq indent (+ bound n00b-indent-offset))))
                 ((and (not tab) (not blank) (> current bound))
                  (setq indent current)))))
        (if (<= (current-column) current)
            (indent-line-to indent)
          (save-excursion (indent-line-to indent)))))))

(defun n00b-mode--write-buffer (file)
  (let ((coding-system-for-write 'utf-8-unix))
    (save-restriction
      (widen)
      (write-region nil nil file nil 'silent))))

(define-derived-mode n00b-mode prog-mode "n00b"
  :syntax-table n00b-mode-syntax-table
  (setq-local comment-start (concat (car n00b-mode--line-comments) " "))
  (setq-local comment-end "")
  (setq-local comment-start-skip
              (concat "\\(?:" (regexp-opt n00b-mode--line-comments) "\\)+[ \t]*"))
  (setq-local syntax-propertize-function #'n00b-mode--syntax-propertize)
  (setq-local font-lock-defaults '(n00b-mode--font-lock-keywords))
  (setq-local indent-line-function #'n00b-indent-line)
  (setq-local indent-tabs-mode n00b-mode--indent-tabs)
  (setq-local tab-width n00b-indent-offset)
  (setq-local electric-indent-chars
              (append (mapcar (lambda (pair) (aref pair 1))
                              (append n00b-mode--brackets n00b-mode--braces))
                      electric-indent-chars))
  (setq-local imenu-generic-expression
              (mapcar (lambda (definition)
                        (list (car definition)
                              (n00b-mode--definition-regexp (nth 1 definition))
                              1))
                      n00b-mode--definitions))
  (when n00b-flymake-enabled
    (add-hook 'flymake-diagnostic-functions #'n00b-flymake-backend nil t))
  (when n00b-format-on-save
    (add-hook 'before-save-hook #'n00b-format-before-save nil t)))

(add-to-list 'auto-mode-alist '("\\.n\\'" . n00b-mode))

(provide 'n00b-mode)
